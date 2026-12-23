/**
 * TestGPUModelTemplate —— GPU 常驻「模型模板池」的行布局、常量口径与镜像一致性（plan T5.1）。
 *
 * ── 为什么分三层 ────────────────────────────────────────────────────────────
 *
 * 模板池的真机落库（`ModelTemplateManager::RegisterModelTemplate`）要一张 VkBuffer，
 * 而 `src/ecs/tests` 下**没有图形设备**（同 `TestCSMIncrementalPass` /
 * `TestGlobalSSBORowRange` 的说明）⇒ 这里分三层把「布局真源」钉死：
 *
 * · A 层（纯数据，可完全执行）：两行结构的宽/对齐/字段偏移、默认值、标志位与
 *   LOD 级常量口径。这一层是 CPU 打包与 GLSL 读取之间的**唯一契约**，一旦漂移
 *   就是整片模型画错位置（且不会报错）。
 *
 * · B 层（GLSL 镜像逐字段对拍）：从 `ShaderLibrary/module/descriptor/ssbo/` 的
 *   生成物里解析出字段序与类型 → 累加 scalar 布局字节数，要求
 *   Σ == sizeof(C++ 行)。生成物是 codegen 产物，改了 C++ 忘了重跑 codegen，
 *   或者手改 .glsl，都会在这里当场炸（不需要设备、不需要编译着色器）。
 *
 * · C 层（源码契约）：真机才能观察的接线（池的 stride/保留行、BDA 地址回填、
 *   展开侧的 `组基址 + part.bucket_slot` 与"代理球更小不得误剔除"）用源码契约钉住。
 */

#include <cfloat>
#include <hgl/scene/ssbo/InstanceCustomData.h>
#include <hgl/scene/ssbo/MeshletRows.h>
#include <hgl/scene/ssbo/MeshletWorkItem.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/geo/MeshletGeometryData.h>
#include <hgl/scene/ssbo/SSBOTypes.h>
#include <hgl/scene/ubo/GlobalAddresses.h>
#include <hgl/scene/ubo/ModelExpansionArena.h>
#include <hgl/ecs/support/cull/GPUCullSystem.h>
#include <hgl/mtl/ShaderBuildContext.h>
#include <hgl/mtl/ShaderArtifactContract.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/ValueArray.h>
#include "../systems/render/collect/RenderCollectInternal.h"

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;
    using namespace hgl::scene;

    int g_failed = 0;

    void Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestGPUModelTemplate 失败: %s", what);
        }
    }

    // ── A 层：行布局 ────────────────────────────────────────────────────────

    bool TestTemplateGroupFormatFallback()
    {
        scene::GeometryVertexFormat format;
        const scene::GeometryVertexFormat *resolved = &format;
        ValueArray<uint32_t> slots;
        slots.Add(123u);

        if (!ecs::detail::render_collect::ResolveTemplateGroupBuildInputs(nullptr, slots, resolved)
            || resolved != &format)
            return false;

        resolved = nullptr;
        return !ecs::detail::render_collect::ResolveTemplateGroupBuildInputs(nullptr, slots, resolved)
            && resolved == nullptr;
    }

    bool TestTaskStageContext()
    {
        using namespace hgl::mtl;
        const uint32_t stages = uint32_t(ShaderStage::Task)
                              | uint32_t(ShaderStage::Mesh)
                              | uint32_t(ShaderStage::Fragment);
        ShaderBuildContext context(PrimitiveType::Triangles, stages);
        const ShaderCreateInfoMap &map = context.GetShaderMap();
        ShaderCreateInfoMap owned;
        if (!owned.IsEmpty() || !owned.Create(ShaderStage::Task)
            || owned.Create(ShaderStage::Task) || owned.GetCount() != 1
            || !owned.GetAt(0) || owned.GetAt(0)->GetShaderStage() != ShaderStage::Task)
            return false;
        owned.Clear();
        if (!owned.IsEmpty() || owned[ShaderStage::Task])
            return false;

        ShaderLinkSpec link{};
        link.mesh_stage.stage = ShaderStage::Mesh;
        link.fragment_stage.stage = ShaderStage::Fragment;
        const ShaderProgramKey without_task = link.BuildKey();
        link.has_task_stage = true;
        if (link.IsValid())
            return false;
        link.task_stage.stage = ShaderStage::Task;
        link.task_stage.definition_hash = 1;
        const ShaderProgramKey with_task = link.BuildKey();
        if (!link.IsValid() || with_task == without_task
            || with_task.GetDigest() == without_task.GetDigest())
            return false;
        link.task_stage.definition_hash = 2;
        if (link.BuildKey() == with_task || link.BuildKey().GetDigest() == with_task.GetDigest())
            return false;
        ShaderProgramKey zero_digest_task = without_task;
        zero_digest_task.has_task_stage = true;
        if (zero_digest_task == without_task
            || zero_digest_task.GetDigest() == without_task.GetDigest())
            return false;

        return context.has_task()
            && map.GetCount() == 3
            && map[ShaderStage::Task]
            && map[ShaderStage::Mesh]
            && map[ShaderStage::Fragment]
            && !map[ShaderStage::Compute]
            && AnsiString(GetShaderArtifactStageSourceExtension(ShaderStage::Task)) == ".task";
    }

    bool TestRowLayout()
    {
        // 两步长必须均一（行号 × 128 = 字节偏移）—— 是"行号即地址"的全部前提。
        if (sizeof(ssbo::ModelTemplateRow) != 128 || sizeof(ssbo::ModelPartRow) != 128)
            return false;

        if (alignof(ssbo::ModelTemplateRow) != 16 || alignof(ssbo::ModelPartRow) != 16)
            return false;

        if (sizeof(ssbo::MeshletDescriptorRow) != 16
            || sizeof(ssbo::MeshletBoundsRow) != 32
            || offsetof(ssbo::MeshletBoundsRow, cone_axis_cutoff_packed) != 28
            || sizeof(ssbo::MeshletVertexRow) != 4
            || sizeof(ssbo::MeshletTriangleRow) != 4
            || sizeof(ssbo::MeshletWorkItem) != 32
            || alignof(ssbo::MeshletWorkItem) != 16
            || offsetof(ssbo::MeshletWorkItem, meshlet_first) != 12
            || offsetof(ssbo::MeshletWorkItem, meshlet_count) != 16
            || offsetof(ssbo::MeshletWorkItem, material_variant) != 20
            || offsetof(ssbo::MeshletWorkItem, meshlet_flags) != 24
            || offsetof(ssbo::MeshletWorkItem, entity_index) != 28
            || hgl::ecs::GPUCullSystem::kMeshletWorkItemCountSlotBytes != 16u
            || hgl::ecs::GPUCullSystem::kMeshletWorkItemCapacity
                != hgl::ecs::GPUCullSystem::kArenaRows
            || sizeof(GlobalAddresses) != 184
            || offsetof(GlobalAddresses, addr_spline_curve_pool) != 168
            || offsetof(GlobalAddresses, addr_spline_section_pool) != 176
            || sizeof(ssbo::SplineCurveRow) != 16
            || sizeof(ssbo::SplineSectionRow) != 128
            // 追加两个 Spline 设备池地址后为 184B，仍保持原字段与 192B 槽步长。
            // 运行期口径与 GlobalAddresses.h 的字段顺序一致：任何人插字段都要在这里同步。
            || offsetof(GlobalAddresses, addr_meshlet_vertex_pool) != 80
            || offsetof(GlobalAddresses, addr_meshlet_triangle_pool) != 88
            || offsetof(GlobalAddresses, addr_cluster_meta_pool) != 96
            || offsetof(GlobalAddresses, addr_cluster_descriptor_pool) != 104
            || offsetof(GlobalAddresses, addr_cluster_bounds_pool) != 112
            || offsetof(GlobalAddresses, addr_cluster_group_pool) != 120
            || offsetof(GlobalAddresses, addr_cluster_member_pool) != 128
            || offsetof(GlobalAddresses, addr_cluster_dgf_block_pool) != 136
            || offsetof(GlobalAddresses, addr_cluster_geometry_base_pool) != 144
            || offsetof(GlobalAddresses, addr_viewport) != 152
            || offsetof(GlobalAddresses, addr_bone_matrix_pool) != 160
            || sizeof(GlobalAddresses) > kGlobalAddressesSlotStride)
            return false;

        // 字段偏移：与 ModelTemplateRows.h 的 static_assert 同口径，但这里**运行期**
        // 再钉一遍（静态断言被谁改掉时会同时失效，运行期这一份不会）。
        const struct
        {
            bool        ok;
            const char *why;
        } kChecks[] =
        {
            { offsetof(ssbo::ModelTemplateRow, part_offset) == 0,
              "ModelTemplateRow.part_offset @0" },
            { offsetof(ssbo::ModelTemplateRow, part_count) == 4,
              "ModelTemplateRow.part_count @4" },
            { offsetof(ssbo::ModelTemplateRow, lod_proxy_template_ids) == 8,
              "ModelTemplateRow.lod_proxy_template_ids @8（3 个 u32 紧排）" },
            { offsetof(ssbo::ModelTemplateRow, lod_screen_ratios) == 20,
              "ModelTemplateRow.lod_screen_ratios @20（3 个 float 紧排）" },
            { offsetof(ssbo::ModelTemplateRow, shadow_proxy_template_id) == 32,
              "ModelTemplateRow.shadow_proxy_template_id @32" },
            { offsetof(ssbo::ModelTemplateRow, flags) == 36,
              "ModelTemplateRow.flags @36" },
            { offsetof(ssbo::ModelTemplateRow, part_bucket_count) == 40,
              "ModelTemplateRow.part_bucket_count @40" },
            { offsetof(ssbo::ModelTemplateRow, shading_group_count) == 44,
              "ModelTemplateRow.shading_group_count @44（原 _pad0[1]）" },
            { offsetof(ssbo::ModelTemplateRow, local_bound_center_radius) == 48,
              "ModelTemplateRow.local_bound_center_radius @48（16B 对齐）" },
            { offsetof(ssbo::ModelTemplateRow, local_bound_extents) == 64,
              "ModelTemplateRow.local_bound_extents @64" },
            { offsetof(ssbo::ModelTemplateRow, template_generation) == 80,
              "ModelTemplateRow.template_generation @80（rh5-cull-history R1，行戳盖写源）" },

            { offsetof(ssbo::ModelPartRow, local_matrix) == 0,
              "ModelPartRow.local_matrix @0（mat4 = 64B）" },
            { offsetof(ssbo::ModelPartRow, aabb_center_radius) == 64,
              "ModelPartRow.aabb_center_radius @64" },
            { offsetof(ssbo::ModelPartRow, aabb_extents) == 80,
              "ModelPartRow.aabb_extents @80" },
            { offsetof(ssbo::ModelPartRow, geometry_id) == 96,
              "ModelPartRow.geometry_id @96" },
            { offsetof(ssbo::ModelPartRow, material_id) == 100,
              "ModelPartRow.material_id @100" },
            { offsetof(ssbo::ModelPartRow, part_flags) == 104,
              "ModelPartRow.part_flags @104" },
            { offsetof(ssbo::ModelPartRow, bucket_slot) == 108,
              "ModelPartRow.bucket_slot @108" },
            { offsetof(ssbo::ModelPartRow, texture_id) == 112,
              "ModelPartRow.texture_id @112（原 _pad0[0]）" },
            { offsetof(ssbo::ModelPartRow, shading_group) == 116,
              "ModelPartRow.shading_group @116（原 _pad0[1]）" },
            { offsetof(ssbo::ModelPartRow, meshlet_offset) == 120,
              "ModelPartRow.meshlet_offset @120" },
            { offsetof(ssbo::ModelPartRow, meshlet_count) == 124,
              "ModelPartRow.meshlet_count @124" },

            // T4.4：实例自定义数据独表（不挤进已被 128B 锁死的 EntityGPU 行）。
            { sizeof(ssbo::InstanceCustomData) == 16u,
              "InstanceCustomData 恰为 16 字节" },
            { alignof(ssbo::InstanceCustomData) == 16, "InstanceCustomData alignas(16)" },
            { offsetof(ssbo::InstanceCustomData, custom_color) == 0,
              "InstanceCustomData.custom_color @0" },
        };

        bool ok = true;
        for (const auto &c : kChecks)
        {
            if (c.ok)
                continue;

            ok = false;
            GLogError(u8"TestGPUModelTemplate 失败: %s", c.why);
        }

        return ok;
    }

    // ── A 层：默认值 / 标志位 / LOD 级常量 ──────────────────────────────────

    bool TestDefaultsAndConstants()
    {
        bool ok = true;

        // 行 0 = 无效模板哨兵；部件无槽哨兵不得与任何真实槽号（含 0）重叠。
        ok = ok && (ssbo::kInvalidModelTemplateID == 0u);
        ok = ok && (ssbo::kModelPartBucketSlotNone == 0xFFFFFFFFu);
        ok = ok && (ssbo::kInstanceCustomDataNone == 0u);

        // LOD 级命名：级 0 = 本体，级 1..3 = 三个代理槽。
        ok = ok && (ssbo::kModelLodProxyCount == 3u);
        ok = ok && (ssbo::kModelLodLevelBody == 0u);
        ok = ok && (ssbo::kModelLodLevelProxyBase == 1u);
        ok = ok && (ssbo::kModelLodLevelCount == 4u);

        // 模板标志位：互不重叠、非零。
        ok = ok && (ssbo::kModelTemplateFlagLodEnabled != 0u);
        ok = ok && (ssbo::kModelTemplateFlagShadowProxy != 0u);
        ok = ok && ((ssbo::kModelTemplateFlagLodEnabled & ssbo::kModelTemplateFlagShadowProxy) == 0u);
        ok = ok && (ssbo::kModelTemplateFlagUnused == 0u);

        // 部件标志位同上。
        ok = ok && (ssbo::kModelPartFlagCanCastShadow != 0u);
        ok = ok && (ssbo::kModelPartFlagIsOpaque != 0u);
        ok = ok && (ssbo::kModelPartFlagHasMaterial != 0u);
        ok = ok && ((ssbo::kModelPartFlagCanCastShadow & ssbo::kModelPartFlagIsOpaque) == 0u);
        ok = ok && ((ssbo::kModelPartFlagHasMaterial
                     & (ssbo::kModelPartFlagCanCastShadow | ssbo::kModelPartFlagIsOpaque)) == 0u);

        // 默认构造：一切都是"无模型"的恒等初值（展开侧不做任何事）。
        const ssbo::ModelTemplateRow tpl;
        ok = ok && (tpl.part_offset == 0u && tpl.part_count == 0u);
        ok = ok && (tpl.part_bucket_count == 0u);
        ok = ok && (tpl.shading_group_count == 1u);   // 单组是恒等初值（旧单材质模板口径）
        ok = ok && (tpl.shadow_proxy_template_id == 0u);
        ok = ok && (tpl.flags == 0u);
        ok = ok && (tpl.local_bound_center_radius.w == 0.0f);   // w=0 ⇒ 没有包围球

        for (uint32_t i = 0; i < ssbo::kModelLodProxyCount; ++i)
        {
            ok = ok && (tpl.lod_proxy_template_ids[i] == 0u);
            ok = ok && (tpl.lod_screen_ratios[i] == 0.0f);
        }

        // 部件行的 NSDMI 必须把"没有桶"设为初值（`Matrix4f local_matrix` 无初值 ⇒ 该行
        // 不能 const 默认构造，只能值初始化）。geometry_id==0 是展开侧的兜底跳过条件。
        ssbo::ModelPartRow part{};
        ok = ok && (part.geometry_id == 0u);
        ok = ok && (part.part_flags == 0u);
        ok = ok && (part.bucket_slot == ssbo::kModelPartBucketSlotNone);
        ok = ok && (ssbo::kModelPartBucketSlotNone != 0u);   // 无槽哨兵不得与真实槽号 0 撞
        // 阶段 1：模板层不定材质 ⇒ 不置 HasMaterial，展开侧回退宿主实体材质（旧路径逐字节不变）。
        ok = ok && ((part.part_flags & ssbo::kModelPartFlagHasMaterial) == 0u);
        ok = ok && (part.material_id == 0u);
        ok = ok && (part.texture_id == 0u);
        ok = ok && (part.shading_group == 0u);
        ok = ok && (part.meshlet_offset == 0u && part.meshlet_count == 0u);

        // Frame-private Early/Late Cluster selection addresses extend the aligned header.
        ok = ok && (sizeof(ModelExpansionArena) == 144);
        ok = ok && (alignof(ModelExpansionArena) == 16);
        ok = ok && (kModelExpansionHeaderBytes >= sizeof(ModelExpansionArena));
        ok = ok && ((kModelExpansionHeaderBytes % 16u) == 0u);
        ok = ok && (offsetof(ModelExpansionArena, flags) == 0);
        ok = ok && (offsetof(ModelExpansionArena, l2w_base_row) == 4);
        ok = ok && (offsetof(ModelExpansionArena, l2w_row_capacity) == 8);
        ok = ok && (offsetof(ModelExpansionArena, bucket_base_count) == 12);
        ok = ok && (offsetof(ModelExpansionArena, bucket_base_addr) == 16);
        ok = ok && (offsetof(ModelExpansionArena, prev_l2w_base_row) == 24);
        ok = ok && (offsetof(ModelExpansionArena, custom_data_addr) == 32);
        ok = ok && (offsetof(ModelExpansionArena, group_bucket_base_addr) == 40);
        ok = ok && (offsetof(ModelExpansionArena, part_history_read_addr) == 48);
        ok = ok && (offsetof(ModelExpansionArena, part_history_write_addr) == 56);
        ok = ok && (offsetof(ModelExpansionArena, late_meshlet_work_items_addr) == 64);
        ok = ok && (offsetof(ModelExpansionArena, late_meshlet_work_item_count_addr) == 72);
        ok = ok && (offsetof(ModelExpansionArena, late_l2w_base_row) == 80);
        ok = ok && (offsetof(ModelExpansionArena, history_flags) == 84);
        ok = ok && (offsetof(ModelExpansionArena, late_instance_sector_offset) == 88);
        ok = ok && (offsetof(ModelExpansionArena, shadow_l2w_base_row) == 92);

        // 二级组基址表容量（阶段 1：每 pass 固定 4096 槽；总槽数 = pass 数 × 单 pass）。
        ok = ok && (kModelExpansionGroupBucketSlotsPerPass == 4096u);
        ok = ok && (kModelExpansionMaxGroupBucketSlots
                    == 2u * kModelExpansionGroupBucketSlotsPerPass);

        // 桶基址表容量必须恰好容纳两个 pass 的整批实体（几何侧同一口径；
        // 容量单源 = RenderOptions §1b ULRE_MAX_VISIBLE_ENTITIES，不钉字面量）。
        ok = ok && (kModelExpansionBucketBaseRowsPerPass
                    == static_cast<uint32_t>(ULRE_MAX_VISIBLE_ENTITIES));
        ok = ok && (kModelExpansionMaxBucketBaseRows
                    == 2u * kModelExpansionBucketBaseRowsPerPass);

        // 逐实例个性化数据行：初值默认为白色不透明 (1,1,1,1)
        const ssbo::InstanceCustomData custom_default;
        ok = ok && (custom_default.custom_color.x == 1.0f
                 && custom_default.custom_color.y == 1.0f
                 && custom_default.custom_color.z == 1.0f
                 && custom_default.custom_color.w == 1.0f);

        const ssbo::InstanceCustomData custom_tint(math::Vector4f(0.5f, 0.2f, 0.8f, 0.5f));
        ok = ok && (custom_tint.custom_color.x == 0.5f
                 && custom_tint.custom_color.y == 0.2f
                 && custom_tint.custom_color.z == 0.8f
                 && custom_tint.custom_color.w == 0.5f);

        return ok;
    }

    bool TestMeshletGeometryDataBuild()
    {
        const float positions[] =
        {
            0.0f, 0.0f, 0.0f,
            1.0f, 0.0f, 0.0f,
            1.0f, 1.0f, 0.0f,
            0.0f, 1.0f, 0.0f
        };
        const uint32_t indices[] = { 0u, 1u, 2u, 0u, 2u, 3u };

        MeshletGeometryData data;
        if (!BuildMeshletGeometryData(positions, 4, indices, 6, data)
            || !data.HasClusterDag()
            || data.clusters.descriptors.GetCount() != 1
            || data.clusters.bounds.GetCount() != 1
            || data.clusters.metas.GetCount() != 1
            || data.clusters.groups.GetCount() != 1
            || data.clusters.members.GetCount() != 1
            || data.clusters.leaf_ids.GetCount() != 1
            || data.vertices.GetCount() != 4
            || data.triangles.GetCount() != 2)
            return false;

        const ssbo::ClusterMetaRow &meta = data.clusters.metas[0];
        if (meta.owner_group != 0u
            || meta.refined_group != ssbo::kClusterGroupNone
            || ssbo::GetClusterDepth(meta) != 0u
            || ssbo::GetClusterFlags(meta) != ssbo::kClusterFlagLeaf
            || meta.reserved != 0u
            || data.clusters.members[0].cluster_index != 0u
            || data.clusters.leaf_ids[0].cluster_index != 0u
            || data.clusters.max_depth != 0u)
            return false;

        const ssbo::ClusterGroupRow &group = data.clusters.groups[0];
        if (group.depth != 0
            || group.member_first != 0u
            || group.member_count != 1u
            || group.flags != ssbo::kClusterGroupFlagTerminal
            || group.error_ext.x != FLT_MAX)
            return false;

        const ssbo::MeshletDescriptorRow &descriptor = data.clusters.descriptors[0];
        if ((descriptor.packed_counts & 0xFFu) != 4u
            || ((descriptor.packed_counts >> 8) & 0xFFu) != 2u
            || descriptor.bounds_index != 0u
            || descriptor.vertex_offset != 0u
            || descriptor.triangle_offset != 0u
            || ssbo::GetMeshletGeometryFormat(descriptor)
                != hgl::shader::contract::MeshletGeometryFormat::Standard)
            return false;

        ssbo::MeshletDescriptorRow dgf_descriptor;
        dgf_descriptor.packed_counts = 0xA5000204u;
        ssbo::SetMeshletGeometryFormat(
            dgf_descriptor, hgl::shader::contract::MeshletGeometryFormat::DGF);
        if (ssbo::GetMeshletGeometryFormat(dgf_descriptor)
                != hgl::shader::contract::MeshletGeometryFormat::DGF
            || (dgf_descriptor.packed_counts & 0xFFFFu) != 0x0204u
            || (dgf_descriptor.packed_counts >> 24) != 0xA5u)
            return false;

        for (int i = 0; i < data.triangles.GetCount(); ++i)
        {
            const uint32_t packed = data.triangles[i].packed_indices;
            if ((packed & 0xFFu) >= 4u
                || ((packed >> 8) & 0xFFu) >= 4u
                || ((packed >> 16) & 0xFFu) >= 4u)
                return false;
        }

        const auto &bounds = data.clusters.bounds[0];
        return bounds.center_radius.w >= 0.0f
            && bounds.cone_axis_cutoff_packed != 0u
            && group.center_radius.w == bounds.center_radius.w;
    }

    bool TestMeshletInvalidIndices()
    {
        const float positions[] = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
        uint32_t indices[] = { 0u, 1u, 2u };
        MeshletGeometryData data;
        const uint32_t invalid_indices[] = { 3u, 4u, 0xFFFFFFFFu };
        for (uint32_t invalid : invalid_indices)
        {
            for (int slot = 0; slot < 3; ++slot)
            {
                indices[0] = 0u;
                indices[1] = 1u;
                indices[2] = 2u;
                if (!BuildMeshletGeometryData(positions, 3, indices, 3, data))
                    return false;

                indices[slot] = invalid;
                if (BuildMeshletGeometryData(positions, 3, indices, 3, data)
                    || data.HasClusterDag()
                    || data.clusters.descriptors.GetCount() != 0 || data.clusters.bounds.GetCount() != 0
                    || data.descriptors.GetCount() != 0 || data.bounds.GetCount() != 0
                    || data.vertices.GetCount() != 0 || data.triangles.GetCount() != 0)
                    return false;
            }
        }

        // Reproduce the failing CascadeShadowMap input shape and late invalid index.
        const float sphere_positions[642 * 3] = {};
        uint32_t sphere_indices[3840] = {};
        sphere_indices[3408] = 576u;
        sphere_indices[3409] = 642u;
        sphere_indices[3410] = 641u;
        return !BuildMeshletGeometryData(sphere_positions, 642, sphere_indices, 3840, data)
            && !data.IsValid();
    }

    bool TestCustomColorModulation()
    {
        // 模拟材质基础颜色与透明度调制逻辑（与 surface_material.glsl 完全等价）：
        // surface.baseColor = material.baseColor * si.vertexColor.rgb;
        // surface.alpha = material.alpha * si.vertexColor.a;
        // 网格阶段：fragVertexColor = GetVertexColor() * ResolveInstanceCustomColor(iid);
        const math::Vector3f mat_base_color(0.8f, 0.6f, 0.4f);
        const float mat_alpha = 0.9f;

        // 情况1：默认未设自定义数据（custom_color 恒等于 (1,1,1,1)），无损透传
        const ssbo::InstanceCustomData default_data;
        const math::Vector4f default_tint = default_data.custom_color;
        const math::Vector3f modulated_color_default(
            mat_base_color.x * default_tint.x,
            mat_base_color.y * default_tint.y,
            mat_base_color.z * default_tint.z);
        const float modulated_alpha_default = mat_alpha * default_tint.w;

        if (modulated_color_default.x != mat_base_color.x
         || modulated_color_default.y != mat_base_color.y
         || modulated_color_default.z != mat_base_color.z
         || modulated_alpha_default != mat_alpha)
        {
            GLogError(u8"TestCustomColorModulation: 默认颜色调制不符合恒等性");
            return false;
        }

        // 情况2：自定义着色与半透明调制
        const ssbo::InstanceCustomData custom_data(math::Vector4f(0.5f, 0.5f, 0.5f, 0.5f));
        const math::Vector4f custom_tint = custom_data.custom_color;
        const math::Vector3f modulated_color_custom(
            mat_base_color.x * custom_tint.x,
            mat_base_color.y * custom_tint.y,
            mat_base_color.z * custom_tint.z);
        const float modulated_alpha_custom = mat_alpha * custom_tint.w;

        const auto abs_diff = [](float a, float b) { return a > b ? a - b : b - a; };
        if (abs_diff(modulated_color_custom.x, 0.4f) > 1e-5f
         || abs_diff(modulated_color_custom.y, 0.3f) > 1e-5f
         || abs_diff(modulated_color_custom.z, 0.2f) > 1e-5f
         || abs_diff(modulated_alpha_custom, 0.45f) > 1e-5f)
        {
            GLogError(u8"TestCustomColorModulation: 自定义颜色与透明度调制数值不正确");
            return false;
        }

        return true;
    }

    bool TestPrevTransformResolution()
    {
        // 模拟 stage_common_head.glsl 中的 ResolvePrevTransformID 寻址契约：
        ModelExpansionArena arena{};
        arena.l2w_base_row = 10000;
        arena.l2w_row_capacity = 4096;
        arena.prev_l2w_base_row = 14096;

        const auto resolve_prev_transform = [&](uint32_t curr_id) -> uint32_t {
            if (arena.prev_l2w_base_row == 0 || arena.l2w_row_capacity == 0)
                return curr_id;
            if (curr_id >= arena.l2w_base_row && curr_id < arena.l2w_base_row + arena.l2w_row_capacity)
            {
                uint32_t inst_row = curr_id - arena.l2w_base_row;
                return static_cast<uint32_t>(arena.prev_l2w_base_row) + inst_row;
            }
            return curr_id;
        };

        // 1. 展开段内实例：正确映射到上一帧展开段
        for (uint32_t inst = 0; inst < 100; ++inst)
        {
            const uint32_t curr_row = arena.l2w_base_row + inst;
            const uint32_t prev_row = resolve_prev_transform(curr_row);
            if (prev_row != arena.prev_l2w_base_row + inst)
            {
                GLogError(u8"TestPrevTransformResolution: 展开段实例上一帧行号映射错误");
                return false;
            }
        }

        // 2. 外部实例（普通实体或静态实体）：回退到 curr_id
        if (resolve_prev_transform(500) != 500
         || resolve_prev_transform(20000) != 20000)
        {
            GLogError(u8"TestPrevTransformResolution: 外部实例未能恒等回退");
            return false;
        }

        // 3. 动态模型变换差异模拟：前帧矩阵与当前帧矩阵正确产生位移差分
        const math::Matrix4f prev_mat = glm::translate(math::Matrix4f(1.0f), math::Vector3f(0.0f, 0.0f, 0.0f));
        const math::Matrix4f curr_mat = glm::translate(math::Matrix4f(1.0f), math::Vector3f(1.0f, 0.0f, 0.0f));
        const math::Vector4f local_vertex(0.0f, 0.0f, 0.0f, 1.0f);

        const math::Vector4f prev_world = prev_mat * local_vertex;
        const math::Vector4f curr_world = curr_mat * local_vertex;

        if (curr_world.x - prev_world.x != 1.0f)
        {
            GLogError(u8"TestPrevTransformResolution: 双矩阵运动差分计算异常");
            return false;
        }

        return true;
    }

    // ── B 层：GLSL 镜像逐字段对拍 ───────────────────────────────────────────

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return !out_text.IsEmpty();
    }

    bool TestMeshletCaptureOffsets()
    {
        AnsiString source;
        if (!ReadSource(OS_TEXT("src/Scene/geo/GeometryCreater.cpp"), source))
            return false;

        // Device-free contract: source capture must use the same suballocation as the accessors.
        return source.Contains("position_vab->Map(geometry_data->GetVertexOffset(), vertex_count)")
            && source.Contains("ibo->Map(geometry_data->GetFirstIndex(), index_count)")
            && !source.Contains("position_vab->Map(0, vertex_count)")
            && !source.Contains("ibo->Map(0, index_count)");
    }

    /// GLSL 基本类型 → 字节数（`scalar` 布局：无隐式填充，宽度即尺寸）。
    uint32_t GlslTypeBytes(const char *type, const size_t len)
    {
        static const struct
        {
            const char *name;
            uint32_t    bytes;
        } kTypes[] =
        {
            { "uint",     4u  }, { "int",      4u }, { "float",    4u },
            { "uint64_t", 8u  }, { "int64_t",  8u },
            { "vec2",     8u  }, { "uvec2",    8u },
            { "vec4",    16u  }, { "uvec4",   16u }, { "ivec4",   16u },
            { "mat4",    64u  },
        };

        for (const auto &t : kTypes)
        {
            const size_t n = strlen(t.name);

            if (n == len && strncmp(type, t.name, n) == 0)
                return t.bytes;
        }

        return 0u;   // 未知类型 ⇒ 上层判失败
    }

    /// 从 `struct <name>` 花括号体里按行取字段并累加尺寸（`scalar` 布局下 Σ 宽度 == 行宽）。
    bool SumGlslStructBytes(const AnsiString &src, const char *struct_name,
                            uint32_t &out_bytes, uint32_t &out_fields)
    {
        const char *p = strstr(src.c_str(), struct_name);

        if (!p)
            return false;

        p = strchr(p, '{');

        if (!p)
            return false;

        ++p;

        out_bytes = 0;
        out_fields = 0;

        while (*p && *p != '}')
        {
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
                ++p;

            if (*p == '}')
                break;

            if (p[0] == '/' && p[1] == '/')
            {
                while (*p && *p != '\n')
                    ++p;
                continue;
            }

            const char *eol = p;
            while (*eol && *eol != '\n')
                ++eol;

            const char *semi = static_cast<const char *>(memchr(p, ';', size_t(eol - p)));

            if (!semi)
            {
                p = eol;
                continue;
            }

            // `类型 名字[N]`：类型 = 首个词，数组长度 = [] 内的十进制数。
            const char *type_begin = p;
            const char *type_end = p;
            while (type_end < semi && *type_end != ' ' && *type_end != '\t')
                ++type_end;

            uint32_t count = 1;
            for (const char *q = type_end; q < semi; ++q)
            {
                if (*q != '[')
                    continue;

                char digits[16] = {};
                int di = 0;

                for (const char *d = q + 1; d < semi && *d >= '0' && *d <= '9' && di < 15; ++d)
                    digits[di++] = *d;

                count = static_cast<uint32_t>(atoi(digits));
                break;
            }

            const uint32_t base = GlslTypeBytes(type_begin, size_t(type_end - type_begin));

            if (base == 0u || count == 0u)
                return false;

            out_bytes += base * count;
            ++out_fields;

            p = semi + 1;
        }

        return out_fields > 0;
    }

    bool TestGlslMirrorParity()
    {
        AnsiString tpl_src, part_src, arena_src;
        AnsiString meshlet_desc_src, meshlet_bounds_src;
        AnsiString meshlet_vertex_src, meshlet_triangle_src;
        AnsiString meshlet_work_item_src;

        if (!ReadSource(OS_TEXT("ShaderLibrary/module/descriptor/ssbo/model_template_row.glsl"), tpl_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/descriptor/ssbo/model_part_row.glsl"), part_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/descriptor/ssbo/model_expansion_arena.glsl"), arena_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/descriptor/ssbo/meshlet_descriptor_row.glsl"), meshlet_desc_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/descriptor/ssbo/meshlet_bounds_row.glsl"), meshlet_bounds_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/descriptor/ssbo/meshlet_vertex_row.glsl"), meshlet_vertex_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/descriptor/ssbo/meshlet_triangle_row.glsl"), meshlet_triangle_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/descriptor/ssbo/meshlet_work_item.glsl"), meshlet_work_item_src))
        {
            GLogError(u8"TestGPUModelTemplate: 无法读取 GLSL 镜像（需在仓库根目录运行）");
            return false;
        }

        struct
        {
            const AnsiString *src;
            const char       *struct_name;
            uint32_t          expect_bytes;
            uint32_t          struct_align;
            uint32_t          expect_fields;
            const char       *why;
        } kCases[] =
        {
            { &tpl_src,   "ModelTemplateRowData",    uint32_t(sizeof(ssbo::ModelTemplateRow)), 16u, 12u,
              "ModelTemplateRowData 镜像字段总宽必须 == 128B 且含 template_generation（rh5-cull-history R1）" },
            { &part_src,  "ModelPartRowData",        uint32_t(sizeof(ssbo::ModelPartRow)),    16u, 11u,
              "ModelPartRowData 镜像字段总宽必须 == 128B 且 meshlet_offset/count 取代尾部填充" },
            { &arena_src, "ModelExpansionArenaData", uint32_t(sizeof(ModelExpansionArena)),   16u, 22u,
              "ModelExpansionArenaData must be 144B with LOD and model batch addresses" },
            { &meshlet_desc_src, "MeshletDescriptorData", uint32_t(sizeof(ssbo::MeshletDescriptorRow)), 16u, 4u,
              "MeshletDescriptorData 镜像必须与 16B C++ 行匹配" },
            { &meshlet_bounds_src, "MeshletBoundsData", uint32_t(sizeof(ssbo::MeshletBoundsRow)), 16u, 3u,
              "MeshletBoundsData 镜像必须与 32B C++ 行匹配" },
            { &meshlet_vertex_src, "MeshletVertexData", uint32_t(sizeof(ssbo::MeshletVertexRow)), 4u, 1u,
              "MeshletVertexData 镜像必须与 4B C++ 行匹配" },
            { &meshlet_triangle_src, "MeshletTriangleData", uint32_t(sizeof(ssbo::MeshletTriangleRow)), 4u, 1u,
              "MeshletTriangleData 镜像必须与 4B C++ 行匹配" },
            { &meshlet_work_item_src, "MeshletWorkItemData", uint32_t(sizeof(ssbo::MeshletWorkItem)), 16u, 8u,
              "MeshletWorkItemData 镜像必须与 32B C++ 行匹配" },
        };

        bool ok = true;

        for (auto &c : kCases)
        {
            uint32_t bytes = 0, fields = 0;

            if (!SumGlslStructBytes(*c.src, c.struct_name, bytes, fields))
            {
                ok = false;
                GLogError(u8"TestGPUModelTemplate 失败: 解析不到 %s", c.struct_name);
                continue;
            }

            const uint32_t stride_bytes =
                ((bytes + c.struct_align - 1u) / c.struct_align) * c.struct_align;
            if (stride_bytes != c.expect_bytes || fields != c.expect_fields)
            {
                ok = false;
                GLogError(u8"TestGPUModelTemplate 失败: %s（镜像 %uB/%u 字段，期望 %uB/%u 字段）",
                          c.why, stride_bytes, fields, c.expect_bytes, c.expect_fields);
            }
        }

        // 生成物必须自报"由 codegen 产出"（手改后这行常被一起删掉）。
        ok = ok && (strstr(tpl_src.c_str(), "@ulre-codegen begin") != nullptr);
        ok = ok && (strstr(part_src.c_str(), "@ulre-codegen begin") != nullptr);
        ok = ok && (strstr(arena_src.c_str(), "@ulre-codegen begin") != nullptr);
        ok = ok && (strstr(meshlet_desc_src.c_str(), "@ulre-codegen begin") != nullptr);
        ok = ok && (strstr(meshlet_bounds_src.c_str(), "@ulre-codegen begin") != nullptr);
        ok = ok && (strstr(meshlet_vertex_src.c_str(), "@ulre-codegen begin") != nullptr);
        ok = ok && (strstr(meshlet_triangle_src.c_str(), "@ulre-codegen begin") != nullptr);

        // 行 0 = 哨兵这一口径必须写进生成物说明（改注释也算改契约）。
        ok = ok && (strstr(tpl_src.c_str(), "行 0") != nullptr);

        return ok;
    }

    // ── C 层：源码契约（真机才可观察的接线） ────────────────────────────────

    bool ContainsToken(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    /// 断言 tokens 依序出现（中间允许任意空白/对齐填充）。
    /// 池配置表的列对齐会被格式化重排，逐字匹配太脆；按"记号序列"钉更稳。
    bool ContainsInOrder(const AnsiString &src, const char *const *tokens, const size_t count)
    {
        const char *p = src.c_str();

        for (size_t i = 0; i < count; ++i)
        {
            const char *hit = strstr(p, tokens[i]);

            if (!hit)
                return false;

            p = hit + strlen(tokens[i]);
        }

        return true;
    }

    bool TestSourceContracts()
    {
        AnsiString registry_src, geometry_src, loader_src, cull_src, mgr_src, builder_src;
        AnsiString stage_head_src, interstage_writer_src, surface_src, orient_src;

        if (!ReadSource(OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"), registry_src)
            || !ReadSource(OS_TEXT("src/Scene/geo/VKGeometry.cpp"), geometry_src)
            || !ReadSource(OS_TEXT("src/Scene/geo/GeometryLoader.cpp"), loader_src)
            || !ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateBuilder.cpp"), builder_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl"), cull_src)
            || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/ModelTemplateManager.cpp"), mgr_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/stage/stage_common_head.glsl"), stage_head_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/stage/interstage_varying_writer.glsl"), interstage_writer_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/provider/surface/surface_material.glsl"), surface_src)
            || !ReadSource(OS_TEXT("ShaderLibrary/module/vertex/helpers/orient_world.glsl"), orient_src))
        {
            GLogError(u8"TestGPUModelTemplate: 无法读取源文件（需在仓库根目录运行）");
            return false;
        }

        if (!ContainsToken(loader_src, "ReadMeshletData")
            || ContainsToken(loader_src, "BuildMeshletGeometryData"))
        {
            GLogError(u8"TestGPUModelTemplate 失败: GeometryLoader 必须读取预烘焙 Meshlet，缺失时保留传统几何");
            return false;
        }

        // 池：stride = 行宽（行号 × 行宽 = 字节偏移的全部前提），且保留行 0 作哨兵。
        static const char *const kTplPoolTokens[] =
            { "ModelTemplatePool", "sizeof(ssbo::ModelTemplateRow)", "4096u", "1u" };
        static const char *const kPartPoolTokens[] =
            { "ModelPartPool", "sizeof(ssbo::ModelPartRow)", "16384u", "1u" };

        // BDA：两个池地址都是**全局**（不是 per-world），展开侧才能跨世界只读。
        static const char *const kTplAddrTokens[] =
            { "addr_model_template_pool", "GetGPUBase(::hgl::scene::GlobalSSBOType::ModelTemplatePool)" };
        static const char *const kPartAddrTokens[] =
            { "addr_model_part_pool", "GetGPUBase(::hgl::scene::GlobalSSBOType::ModelPartPool)" };

        static const char *const kMeshletPoolTokens[] =
        {
            "MeshletVertexPool", "sizeof(ssbo::MeshletVertexRow)", "4194304u", "0u",
            "MeshletTrianglePool", "sizeof(ssbo::MeshletTriangleRow)", "8388608u", "0u"
        };
        static const char *const kMeshletAddressTokens[] =
        {
            "addr_meshlet_vertex_pool", "GetGPUBase(::hgl::scene::GlobalSSBOType::MeshletVertexPool)",
            "addr_meshlet_triangle_pool", "GetGPUBase(::hgl::scene::GlobalSSBOType::MeshletTrianglePool)"
        };

        const bool tpl_pool  = ContainsInOrder(registry_src, kTplPoolTokens,  4);
        const bool part_pool = ContainsInOrder(registry_src, kPartPoolTokens, 4);
        const bool tpl_addr  = ContainsInOrder(registry_src, kTplAddrTokens,  2);
        const bool part_addr = ContainsInOrder(registry_src, kPartAddrTokens, 2);
        const bool meshlet_pools = ContainsInOrder(
            registry_src, kMeshletPoolTokens, sizeof(kMeshletPoolTokens) / sizeof(kMeshletPoolTokens[0]));
        const bool meshlet_addresses = ContainsInOrder(
            registry_src, kMeshletAddressTokens, sizeof(kMeshletAddressTokens) / sizeof(kMeshletAddressTokens[0]));
        static const char *const kMeshletUploadTokens[] =
        {
            "AcquireRowRange(::hgl::scene::GlobalSSBOType::MeshletVertexPool",
            "AcquireRowRange(::hgl::scene::GlobalSSBOType::MeshletTrianglePool",
            "WriteRowRange(::hgl::scene::GlobalSSBOType::MeshletVertexPool",
            "WriteRowRange(::hgl::scene::GlobalSSBOType::MeshletTrianglePool"
        };
        const bool meshlet_uploads = ContainsInOrder(
            geometry_src, kMeshletUploadTokens,
            sizeof(kMeshletUploadTokens) / sizeof(kMeshletUploadTokens[0]));
        const bool model_template_meshlet_link =
            ContainsToken(mgr_src, "row.meshlet_offset = geometry->GetMeshletOffset();")
            && ContainsToken(mgr_src, "row.meshlet_count = geometry->GetMeshletCount();")
            && ContainsToken(builder_src, "row.meshlet_offset = info.meshlet_offset;")
            && ContainsToken(builder_src, "row.meshlet_count = info.meshlet_count;");

        // 展开侧：桶号 = 组基址 + 槽号（"部件 ⇒ 素材桶"的唯一公式；阶段 1 组基址来自二级表）。
        const bool bucket_formula = ContainsToken(cull_src,
            "const uint bucket = part_bucket_base + part.bucket_slot;");
        const bool group_table = ContainsToken(cull_src,
            "ModelGroupBucketBaseRef(group_bucket_addr).values[tag_bucket_base + part.shading_group]");
        const bool part_material = ContainsToken(cull_src,
            "has_part_mtl ? part.material_id : ids_blk.material_id");
        const bool part_texture = ContainsToken(cull_src,
            "has_part_mtl ? part.texture_id : ids_blk.texture_id");
        const bool mask_guard = ContainsToken(cull_src, "if (p < 64u && ((entity.model_part_mask");
        const bool slot_sentinel = ContainsToken(cull_src, "part.bucket_slot == 0xFFFFFFFFu");

        // 代理球更小不得导致误剔除（保守取大）。
        const bool conservative_cull = ContainsToken(cull_src, "max(cull_radius, bound_radius)");

        // LOD：槽序细→粗，从最粗槽往回取第一个满足阈值的。
        const bool lod_coarsest_first = ContainsToken(cull_src,
            "for (uint i = uint(MODEL_LOD_PROXY_COUNT); i > 0u; --i)");

        // 代理回填：本体与全部代理共享一套 bucket_slot 编号（否则代理画错几何）。
        const bool proxy_union = ContainsToken(mgr_src, "union_geoms");
        const bool proxy_renumber = ContainsToken(mgr_src, "updated.part_bucket_count = union_count");

        // 阶段 1：纯几何模板必须显式写单 shading group；代理回填必须并集包围体（防外层误剔）。
        const bool tpl_single_group = ContainsToken(mgr_src, "trow.shading_group_count = 1u");
        const bool proxy_bound_union = ContainsToken(mgr_src, "union_box.Merge(one)");

        // T6.3/T6.4：剔除展开写出自定义颜色，网格与材质着色器消费
        const bool cull_custom_out = ContainsToken(cull_src,
            "InstanceCustomDataBufferRef(custom_data_addr).rows[inst_row].custom_color = custom_color;");
        const bool cull_custom_pool = ContainsToken(cull_src, "instance_custom_data_pool[entity.custom_data_index].custom_color");
        const bool stage_head_resolve = ContainsToken(stage_head_src, "ResolveInstanceCustomColor(uint iid)");
        const bool stage_head_bda = ContainsToken(stage_head_src, "InstanceCustomDataBufferRef(addr_custom).rows[iid].custom_color");
        const bool mesh_varying_color = ContainsToken(interstage_writer_src, "fragVertexColor[vid] = GetVertexColor() * ResolveInstanceCustomColor(gl_InstanceIndex);");
        const bool surface_color = ContainsToken(surface_src, "surface.baseColor = material.baseColor * si.vertexColor.rgb;");
        const bool surface_alpha = ContainsToken(surface_src, "surface.alpha = material.alpha * si.vertexColor.a;");

        // T7.2/T7.3：上一帧矩阵双帧展开与着色器消费契约
        const bool cull_prev_l2w = ContainsToken(cull_src, "l2w_world_write.mats[prev_l2w_row] = prev_part_l2w;");
        const bool stage_head_prev_resolve = ContainsToken(stage_head_src, "ResolvePrevTransformID(uint iid)");
        const bool orient_prev_l2w = ContainsToken(orient_src, "GetPrevL2W()");

        const struct
        {
            bool        ok;
            const char *why;
        } kChecks[] =
        {
            { tpl_pool,  "ModelTemplatePool 池配置必须 stride=sizeof(ModelTemplateRow)、4096 行、保留行 0" },
            { part_pool, "ModelPartPool 池配置必须 stride=sizeof(ModelPartRow)、16384 行、保留行 0" },
            { tpl_addr,  "模板池 BDA 地址必须在全局地址表回填" },
            { part_addr, "部件池 BDA 地址必须在全局地址表回填" },
            { meshlet_pools, "四个 Meshlet 全局池必须按 ABI 行宽和容量登记" },
            { meshlet_addresses, "四个 Meshlet 池 BDA 必须回填全局地址表" },
            { meshlet_uploads, "Geometry 注册时必须申请并写入四类 Meshlet 池区间" },
            { model_template_meshlet_link, "ModelPartRow 必须直接链接 Geometry 的 Meshlet 连续区间" },
            { bucket_formula, "展开侧桶号必须 = 组基址 + part.bucket_slot" },
            { group_table,    "展开侧必须经二级组表按 part.shading_group 取组基址" },
            { part_material,  "部件自带材质必须按 HasMaterial 标志显式选择" },
            { part_texture,   "部件自带纹理必须按 HasMaterial 标志显式选择" },
            { mask_guard,     "部件掩码必须判 p<64（超出范围的部件默认可见，避免移位 UB）" },
            { slot_sentinel,  "无槽部件必须按哨兵跳过（不得落到组首桶）" },
            { conservative_cull, "粗略剔除必须取 max(cull_radius, 生效模板包围球)" },
            { lod_coarsest_first, "LOD 选择必须从最粗槽往回扫描" },
            { proxy_union,    "SetModelTemplateProxies 必须做代理并集重编号" },
            { proxy_renumber, "并集重编号必须把每个参与模板的 part_bucket_count 改成并集大小" },
            { tpl_single_group, "纯几何模板注册必须显式写 shading_group_count = 1" },
            { proxy_bound_union, "代理回填必须把本体与代理的局部包围盒取并集（防外层 6 平面误剔）" },
            { cull_custom_out, "剔除计算必须将 custom_color 写出到 custom_data_addr 指向的输出表（判空后 BDA 解引用，f892761e7 口径）" },
            { cull_custom_pool, "剔除计算必须从 instance_custom_data_pool 采样实体自定义颜色" },
            { stage_head_resolve, "stage_common_head 必须提供 ResolveInstanceCustomColor 接口" },
            { stage_head_bda, "ResolveInstanceCustomColor 必须通过 BDA 寻址取 custom_color" },
            { mesh_varying_color, "网格阶段写入顶点色时必须调制 ResolveInstanceCustomColor" },
            { surface_color, "材质表面求值必须将 baseColor 与 si.vertexColor.rgb 调制" },
            { surface_alpha, "材质表面求值必须将 alpha 与 si.vertexColor.a 调制" },
            { cull_prev_l2w, "剔除计算必须将 prev_part_l2w 写入上一帧展开矩阵段" },
            { stage_head_prev_resolve, "stage_common_head 必须提供 ResolvePrevTransformID 接口" },
            { orient_prev_l2w, "orient_world 必须提供 GetPrevL2W 接口供历史变换消费" },
        };

        bool ok = true;

        for (const auto &c : kChecks)
        {
            if (c.ok)
                continue;

            ok = false;
            GLogError(u8"TestGPUModelTemplate 失败: %s", c.why);
        }

        return ok;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGPUModelTemplate"));

    Check(TestRowLayout(), "行布局（宽/对齐/字段偏移）");
    Check(TestTaskStageContext(), "Task stage context");
    Check(TestTemplateGroupFormatFallback(), "模板组已有顶点格式不受注册表查找失败影响");
    Check(TestMeshletGeometryDataBuild(), "meshoptimizer Meshlet 构建与打包");
    Check(TestMeshletInvalidIndices(), "Meshlet rejects out-of-range indices and clears output");
    Check(TestMeshletCaptureOffsets(), "Meshlet capture respects GeometryBufferPool suballocation offsets");
    Check(TestDefaultsAndConstants(), "默认值与常量口径");
    Check(TestCustomColorModulation(), "自定义颜色与透明度调制");
    Check(TestPrevTransformResolution(), "上一帧矩阵寻址与运动差分");
    Check(TestGlslMirrorParity(), "GLSL 镜像逐字段对拍");
    Check(TestSourceContracts(), "池/展开侧/着色器源码契约");

    if (g_failed > 0)
    {
        GLogError(u8"=== TestGPUModelTemplate: %d 项失败 ===", g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestGPUModelTemplate: 全部测试通过 ===");
    return 0;
}
