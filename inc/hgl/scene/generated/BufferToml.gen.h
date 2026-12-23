// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/scene/ubo/*.h、inc/hgl/scene/ssbo/*.h 的 HGL_UBO* / HGL_SSBO* 结构
//   说明：读写语义 = 键缺失保留 C++ 类内初始值；键存在但类型/长度不符即失败。
//         命名以 `_pad` / `reserved` 开头的字段是对齐填充，不进 TOML。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#pragma once

#include <toml.hpp>
#include <hgl/render/contracts/ViewportInfo.h>
#include <hgl/scene/ssbo/ClusterCutParams.h>
#include <hgl/scene/ssbo/ClusterRows.h>
#include <hgl/scene/ssbo/ClusterSelectionRows.h>
#include <hgl/scene/ssbo/ClusterWorkItem.h>
#include <hgl/scene/ssbo/DgfBlockRow.h>
#include <hgl/scene/ssbo/InstanceCustomData.h>
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/scene/ssbo/MaterialDataRows.h>
#include <hgl/scene/ssbo/MeshletRows.h>
#include <hgl/scene/ssbo/MeshletWorkItem.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/ubo/AmbientEnvInfo.h>
#include <hgl/scene/ubo/ColorPalette.h>
#include <hgl/scene/ubo/GlobalAddresses.h>
#include <hgl/scene/ubo/LightRow.h>
#include <hgl/scene/ubo/ModelExpansionArena.h>
#include <hgl/scene/ubo/ShadowInfo.h>
#include <hgl/scene/ubo/WorldAddresses.h>

namespace hgl::scene::generated
{
    namespace detail
    {
        // 所有 helper 都遵守同一条约定：**键缺失不算错误**（保留 C++ 结构的类内初始值），
        // 键存在但类型/长度不对才算错误。这正是「未给的字段用行结构的默认值」的实现方式，
        // 也是本生成器不需要解析 C++ 初始化表达式的原因。
        inline const toml::value *Find(const toml::value &table, const char *key)
        {
            if (!table.is_table())
                return nullptr;
            const auto &t = table.as_table();
            const auto it = t.find(key);
            return it == t.end() ? nullptr : &it->second;
        }

        inline bool AsFloat(const toml::value &v, float &out)
        {
            if (v.is_floating()) { out = static_cast<float>(v.as_floating()); return true; }
            if (v.is_integer())  { out = static_cast<float>(v.as_integer());  return true; }
            return false;
        }

        template <typename T>
        inline bool AsUnsigned(const toml::value &v, T &out)
        {
            if (!v.is_integer()) return false;
            const auto raw = v.as_integer();
            if (raw < 0) return false;
            out = static_cast<T>(raw);
            return true;
        }

        template <typename T>
        inline bool AsSigned(const toml::value &v, T &out)
        {
            if (!v.is_integer()) return false;
            out = static_cast<T>(v.as_integer());
            return true;
        }

        inline bool AsFloatArray(const toml::value &v, float *out, const int count)
        {
            if (!v.is_array()) return false;
            const auto &a = v.as_array();
            if (static_cast<int>(a.size()) != count) return false;
            for (int i = 0; i < count; ++i)
                if (!AsFloat(a[size_t(i)], out[i])) return false;
            return true;
        }

        template <typename T>
        inline bool AsUnsignedArray(const toml::value &v, T *out, const int count)
        {
            if (!v.is_array()) return false;
            const auto &a = v.as_array();
            if (static_cast<int>(a.size()) != count) return false;
            for (int i = 0; i < count; ++i)
                if (!AsUnsigned(a[size_t(i)], out[i])) return false;
            return true;
        }

        template <typename T>
        inline bool AsSignedArray(const toml::value &v, T *out, const int count)
        {
            if (!v.is_array()) return false;
            const auto &a = v.as_array();
            if (static_cast<int>(a.size()) != count) return false;
            for (int i = 0; i < count; ++i)
                if (!AsSigned(a[size_t(i)], out[i])) return false;
            return true;
        }

        inline toml::value FromFloat(const float v)
        {
            return toml::value(static_cast<toml::value::floating_type>(v));
        }

        inline bool AsFloatVectorArray(const toml::value &v, float *out, const int count, const int comps)
        {
            if (!v.is_array()) return false;
            const auto &a = v.as_array();
            if (static_cast<int>(a.size()) != count) return false;
            for (int i = 0; i < count; ++i)
                if (!AsFloatArray(a[size_t(i)], out + size_t(i) * size_t(comps), comps)) return false;
            return true;
        }

        template <typename T>
        inline bool AsUnsignedVectorArray(const toml::value &v, T *out, const int count, const int comps)
        {
            if (!v.is_array()) return false;
            const auto &a = v.as_array();
            if (static_cast<int>(a.size()) != count) return false;
            for (int i = 0; i < count; ++i)
                if (!AsUnsignedArray(a[size_t(i)], out + size_t(i) * size_t(comps), comps)) return false;
            return true;
        }

        template <typename T>
        inline bool AsSignedVectorArray(const toml::value &v, T *out, const int count, const int comps)
        {
            if (!v.is_array()) return false;
            const auto &a = v.as_array();
            if (static_cast<int>(a.size()) != count) return false;
            for (int i = 0; i < count; ++i)
                if (!AsSignedArray(a[size_t(i)], out + size_t(i) * size_t(comps), comps)) return false;
            return true;
        }

        template <typename T>
        inline toml::value FromInteger(const T v)
        {
            return toml::value(static_cast<toml::value::integer_type>(v));
        }

        inline toml::value FromFloatArray(const float *src, const int count)
        {
            toml::array a;
            a.reserve(size_t(count));
            for (int i = 0; i < count; ++i)
                a.push_back(FromFloat(src[i]));
            return toml::value(std::move(a));
        }

        template <typename T>
        inline toml::value FromIntegerArray(const T *src, const int count)
        {
            toml::array a;
            a.reserve(size_t(count));
            for (int i = 0; i < count; ++i)
                a.push_back(FromInteger(src[i]));
            return toml::value(std::move(a));
        }

        // 向量定长数组（如 vec4 sh[9]）：外层按元素个数、内层按分量个数。
        template <typename T>
        inline toml::value FromVectorArray(const T *src, const int count, const int comps)
        {
            toml::array a;
            a.reserve(size_t(count));
            for (int i = 0; i < count; ++i)
            {
                toml::array c;
                c.reserve(size_t(comps));
                for (int k = 0; k < comps; ++k)
                    c.push_back(FromInteger(src[size_t(i) * size_t(comps) + size_t(k)]));
                a.push_back(toml::value(std::move(c)));
            }
            return toml::value(std::move(a));
        }
    } // namespace detail

    inline bool ReadAmbientEnvInfo(const toml::value &table, hgl::scene::AmbientEnvInfo &out);
    inline bool ReadViewportInfo(const toml::value &table, hgl::scene::ViewportInfo &out);
    inline bool ReadColorPalette(const toml::value &table, hgl::scene::ColorPalette &out);
    inline bool ReadShadowInfo(const toml::value &table, hgl::scene::ShadowInfo &out);
    inline bool ReadShadowCascadeInfo(const toml::value &table, hgl::scene::ShadowCascadeInfo &out);
    inline bool ReadGlobalAddresses(const toml::value &table, hgl::scene::GlobalAddresses &out);
    inline bool ReadWorldAddresses(const toml::value &table, hgl::scene::WorldAddresses &out);
    inline bool ReadLightRow(const toml::value &table, hgl::scene::LightRow &out);
    inline bool ReadInstanceTransformRow(const toml::value &table, hgl::scene::ssbo::InstanceTransformRow &out);
    inline bool ReadPBRSurfaceRow(const toml::value &table, hgl::scene::ssbo::PBRSurfaceRow &out);
    inline bool ReadEmissiveSurfaceRow(const toml::value &table, hgl::scene::ssbo::EmissiveSurfaceRow &out);
    inline bool ReadTransmissionSurfaceRow(const toml::value &table, hgl::scene::ssbo::TransmissionSurfaceRow &out);
    inline bool ReadPBRAdvancedSurfaceRow(const toml::value &table, hgl::scene::ssbo::PBRAdvancedSurfaceRow &out);
    inline bool ReadModelTemplateRow(const toml::value &table, hgl::scene::ssbo::ModelTemplateRow &out);
    inline bool ReadModelPartRow(const toml::value &table, hgl::scene::ssbo::ModelPartRow &out);
    inline bool ReadModelExpansionArena(const toml::value &table, hgl::scene::ModelExpansionArena &out);
    inline bool ReadInstanceCustomData(const toml::value &table, hgl::scene::ssbo::InstanceCustomData &out);
    inline bool ReadMeshletDescriptorRow(const toml::value &table, hgl::scene::ssbo::MeshletDescriptorRow &out);
    inline bool ReadMeshletBoundsRow(const toml::value &table, hgl::scene::ssbo::MeshletBoundsRow &out);
    inline bool ReadMeshletVertexRow(const toml::value &table, hgl::scene::ssbo::MeshletVertexRow &out);
    inline bool ReadMeshletTriangleRow(const toml::value &table, hgl::scene::ssbo::MeshletTriangleRow &out);
    inline bool ReadDgfBlockRow(const toml::value &table, hgl::scene::ssbo::DgfBlockRow &out);
    inline bool ReadMeshletWorkItem(const toml::value &table, hgl::scene::ssbo::MeshletWorkItem &out);
    inline bool ReadClusterMetaRow(const toml::value &table, hgl::scene::ssbo::ClusterMetaRow &out);
    inline bool ReadClusterGroupRow(const toml::value &table, hgl::scene::ssbo::ClusterGroupRow &out);
    inline bool ReadClusterMemberRow(const toml::value &table, hgl::scene::ssbo::ClusterMemberRow &out);
    inline bool ReadClusterWorkItem(const toml::value &table, hgl::scene::ssbo::ClusterWorkItem &out);
    inline bool ReadClusterCutParams(const toml::value &table, hgl::scene::ssbo::ClusterCutParams &out);
    inline bool ReadClusterSelectedRow(const toml::value &table, hgl::scene::ssbo::ClusterSelectedRow &out);
    inline bool ReadClusterVisibleRow(const toml::value &table, hgl::scene::ssbo::ClusterVisibleRow &out);
    inline bool ReadClusterSelectionHeader(const toml::value &table, hgl::scene::ssbo::ClusterSelectionHeader &out);
    inline bool ReadClusterGeometryBaseRow(const toml::value &table, hgl::scene::ssbo::ClusterGeometryBaseRow &out);
    inline toml::value WriteAmbientEnvInfo(const hgl::scene::AmbientEnvInfo &in);
    inline toml::value WriteViewportInfo(const hgl::scene::ViewportInfo &in);
    inline toml::value WriteColorPalette(const hgl::scene::ColorPalette &in);
    inline toml::value WriteShadowInfo(const hgl::scene::ShadowInfo &in);
    inline toml::value WriteShadowCascadeInfo(const hgl::scene::ShadowCascadeInfo &in);
    inline toml::value WriteGlobalAddresses(const hgl::scene::GlobalAddresses &in);
    inline toml::value WriteWorldAddresses(const hgl::scene::WorldAddresses &in);
    inline toml::value WriteLightRow(const hgl::scene::LightRow &in);
    inline toml::value WriteInstanceTransformRow(const hgl::scene::ssbo::InstanceTransformRow &in);
    inline toml::value WritePBRSurfaceRow(const hgl::scene::ssbo::PBRSurfaceRow &in);
    inline toml::value WriteEmissiveSurfaceRow(const hgl::scene::ssbo::EmissiveSurfaceRow &in);
    inline toml::value WriteTransmissionSurfaceRow(const hgl::scene::ssbo::TransmissionSurfaceRow &in);
    inline toml::value WritePBRAdvancedSurfaceRow(const hgl::scene::ssbo::PBRAdvancedSurfaceRow &in);
    inline toml::value WriteModelTemplateRow(const hgl::scene::ssbo::ModelTemplateRow &in);
    inline toml::value WriteModelPartRow(const hgl::scene::ssbo::ModelPartRow &in);
    inline toml::value WriteModelExpansionArena(const hgl::scene::ModelExpansionArena &in);
    inline toml::value WriteInstanceCustomData(const hgl::scene::ssbo::InstanceCustomData &in);
    inline toml::value WriteMeshletDescriptorRow(const hgl::scene::ssbo::MeshletDescriptorRow &in);
    inline toml::value WriteMeshletBoundsRow(const hgl::scene::ssbo::MeshletBoundsRow &in);
    inline toml::value WriteMeshletVertexRow(const hgl::scene::ssbo::MeshletVertexRow &in);
    inline toml::value WriteMeshletTriangleRow(const hgl::scene::ssbo::MeshletTriangleRow &in);
    inline toml::value WriteDgfBlockRow(const hgl::scene::ssbo::DgfBlockRow &in);
    inline toml::value WriteMeshletWorkItem(const hgl::scene::ssbo::MeshletWorkItem &in);
    inline toml::value WriteClusterMetaRow(const hgl::scene::ssbo::ClusterMetaRow &in);
    inline toml::value WriteClusterGroupRow(const hgl::scene::ssbo::ClusterGroupRow &in);
    inline toml::value WriteClusterMemberRow(const hgl::scene::ssbo::ClusterMemberRow &in);
    inline toml::value WriteClusterWorkItem(const hgl::scene::ssbo::ClusterWorkItem &in);
    inline toml::value WriteClusterCutParams(const hgl::scene::ssbo::ClusterCutParams &in);
    inline toml::value WriteClusterSelectedRow(const hgl::scene::ssbo::ClusterSelectedRow &in);
    inline toml::value WriteClusterVisibleRow(const hgl::scene::ssbo::ClusterVisibleRow &in);
    inline toml::value WriteClusterSelectionHeader(const hgl::scene::ssbo::ClusterSelectionHeader &in);
    inline toml::value WriteClusterGeometryBaseRow(const hgl::scene::ssbo::ClusterGeometryBaseRow &in);

    inline bool ReadAmbientEnvInfo(const toml::value &table, hgl::scene::AmbientEnvInfo &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "env_tex"))
        {
            if (!detail::AsUnsignedArray(*v, &out.env_tex.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "ldr_param"))
        {
            if (!detail::AsFloatArray(*v, &out.ldr_param.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "sh"))
        {
            if (!detail::AsFloatVectorArray(*v, &out.sh[0].x, 9, 4)) return false;
        }
        return true;
    }

    inline bool ReadViewportInfo(const toml::value &table, hgl::scene::ViewportInfo &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "ortho_matrix"))
        {
            if (!detail::AsFloatArray(*v, &out.ortho_matrix[0][0], 16)) return false;
        }
        if (const toml::value *v = detail::Find(table, "canvas_resolution"))
        {
            if (!detail::AsUnsignedArray(*v, &out.canvas_resolution.x, 2)) return false;
        }
        if (const toml::value *v = detail::Find(table, "viewport_resolution"))
        {
            if (!detail::AsUnsignedArray(*v, &out.viewport_resolution.x, 2)) return false;
        }
        if (const toml::value *v = detail::Find(table, "inv_viewport_resolution"))
        {
            if (!detail::AsFloatArray(*v, &out.inv_viewport_resolution.x, 2)) return false;
        }
        return true;
    }

    inline bool ReadColorPalette(const toml::value &table, hgl::scene::ColorPalette &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "color"))
        {
            if (!detail::AsUnsignedArray(*v, out.color, 256)) return false;
        }
        return true;
    }

    inline bool ReadShadowInfo(const toml::value &table, hgl::scene::ShadowInfo &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "shadow_vp"))
        {
            if (!detail::AsFloatArray(*v, &out.shadow_vp[0][0], 16)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shadow_params"))
        {
            if (!detail::AsFloatArray(*v, &out.shadow_params.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shadow_map_size"))
        {
            if (!detail::AsFloatArray(*v, &out.shadow_map_size.x, 2)) return false;
        }
        if (const toml::value *v = detail::Find(table, "inv_shadow_map_size"))
        {
            if (!detail::AsFloatArray(*v, &out.inv_shadow_map_size.x, 2)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shadow_tex"))
        {
            if (!detail::AsUnsignedArray(*v, &out.shadow_tex.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "csm_params"))
        {
            if (!detail::AsUnsignedArray(*v, &out.csm_params.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cascades"))
        {
            if (!v->is_array()) return false;
            const auto &a = v->as_array();
            if (a.size() != 4) return false;
            for (size_t i = 0; i < 4; ++i)
                if (!ReadShadowCascadeInfo(a[i], out.cascades[i])) return false;
        }
        return true;
    }

    inline bool ReadShadowCascadeInfo(const toml::value &table, hgl::scene::ShadowCascadeInfo &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "shadow_vp"))
        {
            if (!detail::AsFloatArray(*v, &out.shadow_vp[0][0], 16)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shadow_params"))
        {
            if (!detail::AsFloatArray(*v, &out.shadow_params.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shadow_map_size"))
        {
            if (!detail::AsFloatArray(*v, &out.shadow_map_size.x, 2)) return false;
        }
        if (const toml::value *v = detail::Find(table, "inv_shadow_map_size"))
        {
            if (!detail::AsFloatArray(*v, &out.inv_shadow_map_size.x, 2)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shadow_tex"))
        {
            if (!detail::AsUnsignedArray(*v, &out.shadow_tex.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cascade_params"))
        {
            if (!detail::AsFloatArray(*v, &out.cascade_params.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cache_origin"))
        {
            if (!detail::AsFloatArray(*v, &out.cache_origin.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cache_offset"))
        {
            if (!detail::AsUnsignedArray(*v, &out.cache_offset.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cache_valid_rect"))
        {
            if (!detail::AsUnsignedArray(*v, &out.cache_valid_rect.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "card_depth_tex"))
        {
            if (!detail::AsUnsignedArray(*v, &out.card_depth_tex.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "card_owner_tex"))
        {
            if (!detail::AsUnsignedArray(*v, &out.card_owner_tex.x, 4)) return false;
        }
        return true;
    }

    inline bool ReadGlobalAddresses(const toml::value &table, hgl::scene::GlobalAddresses &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "addr_mesh_draw_params_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_mesh_draw_params_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_geometry_aabb"))
        {
            if (!detail::AsUnsigned(*v, out.addr_geometry_aabb)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_pbr_surface"))
        {
            if (!detail::AsUnsigned(*v, out.addr_pbr_surface)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_emissive_surface"))
        {
            if (!detail::AsUnsigned(*v, out.addr_emissive_surface)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_transmission_surface"))
        {
            if (!detail::AsUnsigned(*v, out.addr_transmission_surface)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_pbr_advanced_surface"))
        {
            if (!detail::AsUnsigned(*v, out.addr_pbr_advanced_surface)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_color_palette"))
        {
            if (!detail::AsUnsigned(*v, out.addr_color_palette)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_model_template_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_model_template_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_model_part_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_model_part_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_instance_custom_data"))
        {
            if (!detail::AsUnsigned(*v, out.addr_instance_custom_data)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_meshlet_vertex_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_meshlet_vertex_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_meshlet_triangle_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_meshlet_triangle_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_cluster_meta_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_cluster_meta_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_cluster_descriptor_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_cluster_descriptor_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_cluster_bounds_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_cluster_bounds_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_cluster_group_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_cluster_group_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_cluster_member_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_cluster_member_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_cluster_dgf_block_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_cluster_dgf_block_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_cluster_geometry_base_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_cluster_geometry_base_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_viewport"))
        {
            if (!detail::AsUnsigned(*v, out.addr_viewport)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_bone_matrix_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_bone_matrix_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_spline_curve_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_spline_curve_pool)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_spline_section_pool"))
        {
            if (!detail::AsUnsigned(*v, out.addr_spline_section_pool)) return false;
        }
        return true;
    }

    inline bool ReadWorldAddresses(const toml::value &table, hgl::scene::WorldAddresses &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "addr_camera_info"))
        {
            if (!detail::AsUnsigned(*v, out.addr_camera_info)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_shadow"))
        {
            if (!detail::AsUnsigned(*v, out.addr_shadow)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_entity_gpu"))
        {
            if (!detail::AsUnsigned(*v, out.addr_entity_gpu)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_l2w"))
        {
            if (!detail::AsUnsigned(*v, out.addr_l2w)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_entity_render_ids"))
        {
            if (!detail::AsUnsigned(*v, out.addr_entity_render_ids)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_lights"))
        {
            if (!detail::AsUnsigned(*v, out.addr_lights)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_ambient_env"))
        {
            if (!detail::AsUnsigned(*v, out.addr_ambient_env)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_model_expansion"))
        {
            if (!detail::AsUnsigned(*v, out.addr_model_expansion)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_meshlet_work_items"))
        {
            if (!detail::AsUnsigned(*v, out.addr_meshlet_work_items)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_meshlet_work_item_count"))
        {
            if (!detail::AsUnsigned(*v, out.addr_meshlet_work_item_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_hzb_depth"))
        {
            if (!detail::AsUnsigned(*v, out.addr_hzb_depth)) return false;
        }
        if (const toml::value *v = detail::Find(table, "hzb_width"))
        {
            if (!detail::AsUnsigned(*v, out.hzb_width)) return false;
        }
        if (const toml::value *v = detail::Find(table, "hzb_height"))
        {
            if (!detail::AsUnsigned(*v, out.hzb_height)) return false;
        }
        if (const toml::value *v = detail::Find(table, "hzb_mip_count"))
        {
            if (!detail::AsUnsigned(*v, out.hzb_mip_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "hzb_reserved"))
        {
            if (!detail::AsUnsigned(*v, out.hzb_reserved)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_cull_diagnostic"))
        {
            if (!detail::AsUnsigned(*v, out.addr_cull_diagnostic)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cull_diagnostic_capacity"))
        {
            if (!detail::AsUnsigned(*v, out.cull_diagnostic_capacity)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cull_diagnostic_reserved"))
        {
            if (!detail::AsUnsigned(*v, out.cull_diagnostic_reserved)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_bone_offset_out"))
        {
            if (!detail::AsUnsigned(*v, out.addr_bone_offset_out)) return false;
        }
        return true;
    }

    inline bool ReadLightRow(const toml::value &table, hgl::scene::LightRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "type"))
        {
            if (!detail::AsUnsigned(*v, out.type)) return false;
        }
        if (const toml::value *v = detail::Find(table, "flags"))
        {
            if (!detail::AsUnsigned(*v, out.flags)) return false;
        }
        if (const toml::value *v = detail::Find(table, "direction_intensity"))
        {
            if (!detail::AsFloatArray(*v, &out.direction_intensity.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "color_angle"))
        {
            if (!detail::AsFloatArray(*v, &out.color_angle.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shadow_kind"))
        {
            if (!detail::AsUnsigned(*v, out.shadow_kind)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shadow_index"))
        {
            if (!detail::AsUnsigned(*v, out.shadow_index)) return false;
        }
        return true;
    }

    inline bool ReadInstanceTransformRow(const toml::value &table, hgl::scene::ssbo::InstanceTransformRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "position"))
        {
            if (!detail::AsFloatArray(*v, out.position, 3)) return false;
        }
        if (const toml::value *v = detail::Find(table, "rotation"))
        {
            if (!detail::AsFloatArray(*v, out.rotation, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "scale"))
        {
            if (!detail::AsFloatArray(*v, out.scale, 3)) return false;
        }
        if (const toml::value *v = detail::Find(table, "pixel_size"))
        {
            if (!detail::AsFloatArray(*v, out.pixel_size, 2)) return false;
        }
        if (const toml::value *v = detail::Find(table, "texture_layer"))
        {
            if (!detail::AsUnsigned(*v, out.texture_layer)) return false;
        }
        if (const toml::value *v = detail::Find(table, "flags"))
        {
            if (!detail::AsUnsigned(*v, out.flags)) return false;
        }
        return true;
    }

    inline bool ReadPBRSurfaceRow(const toml::value &table, hgl::scene::ssbo::PBRSurfaceRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "base_color"))
        {
            if (!detail::AsFloatArray(*v, &out.base_color.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "metallic"))
        {
            if (!detail::AsFloat(*v, out.metallic)) return false;
        }
        if (const toml::value *v = detail::Find(table, "roughness"))
        {
            if (!detail::AsFloat(*v, out.roughness)) return false;
        }
        if (const toml::value *v = detail::Find(table, "normal_scale"))
        {
            if (!detail::AsFloat(*v, out.normal_scale)) return false;
        }
        if (const toml::value *v = detail::Find(table, "fresnel"))
        {
            if (!detail::AsFloat(*v, out.fresnel)) return false;
        }
        return true;
    }

    inline bool ReadEmissiveSurfaceRow(const toml::value &table, hgl::scene::ssbo::EmissiveSurfaceRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "color"))
        {
            if (!detail::AsFloatArray(*v, &out.color.x, 4)) return false;
        }
        return true;
    }

    inline bool ReadTransmissionSurfaceRow(const toml::value &table, hgl::scene::ssbo::TransmissionSurfaceRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "trans_color"))
        {
            if (!detail::AsUnsigned(*v, out.trans_color)) return false;
        }
        return true;
    }

    inline bool ReadPBRAdvancedSurfaceRow(const toml::value &table, hgl::scene::ssbo::PBRAdvancedSurfaceRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "base_color"))
        {
            if (!detail::AsFloatArray(*v, &out.base_color.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "metallic"))
        {
            if (!detail::AsFloat(*v, out.metallic)) return false;
        }
        if (const toml::value *v = detail::Find(table, "roughness"))
        {
            if (!detail::AsFloat(*v, out.roughness)) return false;
        }
        if (const toml::value *v = detail::Find(table, "normal_scale"))
        {
            if (!detail::AsFloat(*v, out.normal_scale)) return false;
        }
        if (const toml::value *v = detail::Find(table, "fresnel"))
        {
            if (!detail::AsFloat(*v, out.fresnel)) return false;
        }
        if (const toml::value *v = detail::Find(table, "clearcoat"))
        {
            if (!detail::AsFloat(*v, out.clearcoat)) return false;
        }
        if (const toml::value *v = detail::Find(table, "clearcoat_roughness"))
        {
            if (!detail::AsFloat(*v, out.clearcoat_roughness)) return false;
        }
        if (const toml::value *v = detail::Find(table, "sheen_roughness"))
        {
            if (!detail::AsFloat(*v, out.sheen_roughness)) return false;
        }
        if (const toml::value *v = detail::Find(table, "anisotropy"))
        {
            if (!detail::AsFloat(*v, out.anisotropy)) return false;
        }
        if (const toml::value *v = detail::Find(table, "sheen_color"))
        {
            if (!detail::AsUnsigned(*v, out.sheen_color)) return false;
        }
        if (const toml::value *v = detail::Find(table, "subsurface_power"))
        {
            if (!detail::AsFloat(*v, out.subsurface_power)) return false;
        }
        if (const toml::value *v = detail::Find(table, "thickness"))
        {
            if (!detail::AsFloat(*v, out.thickness)) return false;
        }
        return true;
    }

    inline bool ReadModelTemplateRow(const toml::value &table, hgl::scene::ssbo::ModelTemplateRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "part_offset"))
        {
            if (!detail::AsUnsigned(*v, out.part_offset)) return false;
        }
        if (const toml::value *v = detail::Find(table, "part_count"))
        {
            if (!detail::AsUnsigned(*v, out.part_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "lod_proxy_template_ids"))
        {
            if (!detail::AsUnsignedArray(*v, out.lod_proxy_template_ids, 3)) return false;
        }
        if (const toml::value *v = detail::Find(table, "lod_screen_ratios"))
        {
            if (!detail::AsFloatArray(*v, out.lod_screen_ratios, 3)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shadow_proxy_template_id"))
        {
            if (!detail::AsUnsigned(*v, out.shadow_proxy_template_id)) return false;
        }
        if (const toml::value *v = detail::Find(table, "flags"))
        {
            if (!detail::AsUnsigned(*v, out.flags)) return false;
        }
        if (const toml::value *v = detail::Find(table, "part_bucket_count"))
        {
            if (!detail::AsUnsigned(*v, out.part_bucket_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shading_group_count"))
        {
            if (!detail::AsUnsigned(*v, out.shading_group_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "local_bound_center_radius"))
        {
            if (!detail::AsFloatArray(*v, &out.local_bound_center_radius.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "local_bound_extents"))
        {
            if (!detail::AsFloatArray(*v, &out.local_bound_extents.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "template_generation"))
        {
            if (!detail::AsUnsigned(*v, out.template_generation)) return false;
        }
        return true;
    }

    inline bool ReadModelPartRow(const toml::value &table, hgl::scene::ssbo::ModelPartRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "local_matrix"))
        {
            if (!detail::AsFloatArray(*v, &out.local_matrix[0][0], 16)) return false;
        }
        if (const toml::value *v = detail::Find(table, "aabb_center_radius"))
        {
            if (!detail::AsFloatArray(*v, &out.aabb_center_radius.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "aabb_extents"))
        {
            if (!detail::AsFloatArray(*v, &out.aabb_extents.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "geometry_id"))
        {
            if (!detail::AsUnsigned(*v, out.geometry_id)) return false;
        }
        if (const toml::value *v = detail::Find(table, "material_id"))
        {
            if (!detail::AsUnsigned(*v, out.material_id)) return false;
        }
        if (const toml::value *v = detail::Find(table, "part_flags"))
        {
            if (!detail::AsUnsigned(*v, out.part_flags)) return false;
        }
        if (const toml::value *v = detail::Find(table, "bucket_slot"))
        {
            if (!detail::AsUnsigned(*v, out.bucket_slot)) return false;
        }
        if (const toml::value *v = detail::Find(table, "texture_id"))
        {
            if (!detail::AsUnsigned(*v, out.texture_id)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shading_group"))
        {
            if (!detail::AsUnsigned(*v, out.shading_group)) return false;
        }
        if (const toml::value *v = detail::Find(table, "meshlet_offset"))
        {
            if (!detail::AsUnsigned(*v, out.meshlet_offset)) return false;
        }
        if (const toml::value *v = detail::Find(table, "meshlet_count"))
        {
            if (!detail::AsUnsigned(*v, out.meshlet_count)) return false;
        }
        return true;
    }

    inline bool ReadModelExpansionArena(const toml::value &table, hgl::scene::ModelExpansionArena &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "flags"))
        {
            if (!detail::AsUnsigned(*v, out.flags)) return false;
        }
        if (const toml::value *v = detail::Find(table, "l2w_base_row"))
        {
            if (!detail::AsUnsigned(*v, out.l2w_base_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "l2w_row_capacity"))
        {
            if (!detail::AsUnsigned(*v, out.l2w_row_capacity)) return false;
        }
        if (const toml::value *v = detail::Find(table, "bucket_base_count"))
        {
            if (!detail::AsUnsigned(*v, out.bucket_base_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "bucket_base_addr"))
        {
            if (!detail::AsUnsigned(*v, out.bucket_base_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "prev_l2w_base_row"))
        {
            if (!detail::AsUnsigned(*v, out.prev_l2w_base_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "custom_data_addr"))
        {
            if (!detail::AsUnsigned(*v, out.custom_data_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "group_bucket_base_addr"))
        {
            if (!detail::AsUnsigned(*v, out.group_bucket_base_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "part_history_read_addr"))
        {
            if (!detail::AsUnsigned(*v, out.part_history_read_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "part_history_write_addr"))
        {
            if (!detail::AsUnsigned(*v, out.part_history_write_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "late_meshlet_work_items_addr"))
        {
            if (!detail::AsUnsigned(*v, out.late_meshlet_work_items_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "late_meshlet_work_item_count_addr"))
        {
            if (!detail::AsUnsigned(*v, out.late_meshlet_work_item_count_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "late_l2w_base_row"))
        {
            if (!detail::AsUnsigned(*v, out.late_l2w_base_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "history_flags"))
        {
            if (!detail::AsUnsigned(*v, out.history_flags)) return false;
        }
        if (const toml::value *v = detail::Find(table, "late_instance_sector_offset"))
        {
            if (!detail::AsUnsigned(*v, out.late_instance_sector_offset)) return false;
        }
        if (const toml::value *v = detail::Find(table, "shadow_l2w_base_row"))
        {
            if (!detail::AsUnsigned(*v, out.shadow_l2w_base_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cluster_lod_early_addr"))
        {
            if (!detail::AsUnsigned(*v, out.cluster_lod_early_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cluster_lod_late_addr"))
        {
            if (!detail::AsUnsigned(*v, out.cluster_lod_late_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "batch_entity_desc_addr"))
        {
            if (!detail::AsUnsigned(*v, out.batch_entity_desc_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "batch_matrix_addr"))
        {
            if (!detail::AsUnsigned(*v, out.batch_matrix_addr)) return false;
        }
        if (const toml::value *v = detail::Find(table, "batch_matrix_capacity"))
        {
            if (!detail::AsUnsigned(*v, out.batch_matrix_capacity)) return false;
        }
        if (const toml::value *v = detail::Find(table, "batch_padding"))
        {
            if (!detail::AsUnsigned(*v, out.batch_padding)) return false;
        }
        return true;
    }

    inline bool ReadInstanceCustomData(const toml::value &table, hgl::scene::ssbo::InstanceCustomData &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "custom_color"))
        {
            if (!detail::AsFloatArray(*v, &out.custom_color.x, 4)) return false;
        }
        return true;
    }

    inline bool ReadMeshletDescriptorRow(const toml::value &table, hgl::scene::ssbo::MeshletDescriptorRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "vertex_offset"))
        {
            if (!detail::AsUnsigned(*v, out.vertex_offset)) return false;
        }
        if (const toml::value *v = detail::Find(table, "triangle_offset"))
        {
            if (!detail::AsUnsigned(*v, out.triangle_offset)) return false;
        }
        if (const toml::value *v = detail::Find(table, "bounds_index"))
        {
            if (!detail::AsUnsigned(*v, out.bounds_index)) return false;
        }
        if (const toml::value *v = detail::Find(table, "packed_counts"))
        {
            if (!detail::AsUnsigned(*v, out.packed_counts)) return false;
        }
        return true;
    }

    inline bool ReadMeshletBoundsRow(const toml::value &table, hgl::scene::ssbo::MeshletBoundsRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "center_radius"))
        {
            if (!detail::AsFloatArray(*v, &out.center_radius.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cone_apex"))
        {
            if (!detail::AsFloatArray(*v, out.cone_apex, 3)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cone_axis_cutoff_packed"))
        {
            if (!detail::AsUnsigned(*v, out.cone_axis_cutoff_packed)) return false;
        }
        return true;
    }

    inline bool ReadMeshletVertexRow(const toml::value &table, hgl::scene::ssbo::MeshletVertexRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "vertex_index"))
        {
            if (!detail::AsUnsigned(*v, out.vertex_index)) return false;
        }
        return true;
    }

    inline bool ReadMeshletTriangleRow(const toml::value &table, hgl::scene::ssbo::MeshletTriangleRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "packed_indices"))
        {
            if (!detail::AsUnsigned(*v, out.packed_indices)) return false;
        }
        return true;
    }

    inline bool ReadDgfBlockRow(const toml::value &table, hgl::scene::ssbo::DgfBlockRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "words"))
        {
            if (!detail::AsUnsignedArray(*v, out.words, 32)) return false;
        }
        return true;
    }

    inline bool ReadMeshletWorkItem(const toml::value &table, hgl::scene::ssbo::MeshletWorkItem &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "instance_row"))
        {
            if (!detail::AsUnsigned(*v, out.instance_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "part_row"))
        {
            if (!detail::AsUnsigned(*v, out.part_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "geometry_id"))
        {
            if (!detail::AsUnsigned(*v, out.geometry_id)) return false;
        }
        if (const toml::value *v = detail::Find(table, "meshlet_first"))
        {
            if (!detail::AsUnsigned(*v, out.meshlet_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "meshlet_count"))
        {
            if (!detail::AsUnsigned(*v, out.meshlet_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "material_variant"))
        {
            if (!detail::AsUnsigned(*v, out.material_variant)) return false;
        }
        if (const toml::value *v = detail::Find(table, "meshlet_flags"))
        {
            if (!detail::AsUnsigned(*v, out.meshlet_flags)) return false;
        }
        if (const toml::value *v = detail::Find(table, "entity_index"))
        {
            if (!detail::AsUnsigned(*v, out.entity_index)) return false;
        }
        return true;
    }

    inline bool ReadClusterMetaRow(const toml::value &table, hgl::scene::ssbo::ClusterMetaRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "owner_group"))
        {
            if (!detail::AsUnsigned(*v, out.owner_group)) return false;
        }
        if (const toml::value *v = detail::Find(table, "refined_group"))
        {
            if (!detail::AsUnsigned(*v, out.refined_group)) return false;
        }
        if (const toml::value *v = detail::Find(table, "depth_flags"))
        {
            if (!detail::AsUnsigned(*v, out.depth_flags)) return false;
        }
        return true;
    }

    inline bool ReadClusterGroupRow(const toml::value &table, hgl::scene::ssbo::ClusterGroupRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "center_radius"))
        {
            if (!detail::AsFloatArray(*v, &out.center_radius.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "error_ext"))
        {
            if (!detail::AsFloatArray(*v, &out.error_ext.x, 4)) return false;
        }
        if (const toml::value *v = detail::Find(table, "depth"))
        {
            if (!detail::AsSigned(*v, out.depth)) return false;
        }
        if (const toml::value *v = detail::Find(table, "member_first"))
        {
            if (!detail::AsUnsigned(*v, out.member_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "member_count"))
        {
            if (!detail::AsUnsigned(*v, out.member_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "flags"))
        {
            if (!detail::AsUnsigned(*v, out.flags)) return false;
        }
        return true;
    }

    inline bool ReadClusterMemberRow(const toml::value &table, hgl::scene::ssbo::ClusterMemberRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "cluster_index"))
        {
            if (!detail::AsUnsigned(*v, out.cluster_index)) return false;
        }
        return true;
    }

    inline bool ReadClusterWorkItem(const toml::value &table, hgl::scene::ssbo::ClusterWorkItem &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "instance_row"))
        {
            if (!detail::AsUnsigned(*v, out.instance_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "part_row"))
        {
            if (!detail::AsUnsigned(*v, out.part_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "geometry_id"))
        {
            if (!detail::AsUnsigned(*v, out.geometry_id)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cluster_first"))
        {
            if (!detail::AsUnsigned(*v, out.cluster_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cluster_count"))
        {
            if (!detail::AsUnsigned(*v, out.cluster_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "material_variant"))
        {
            if (!detail::AsUnsigned(*v, out.material_variant)) return false;
        }
        if (const toml::value *v = detail::Find(table, "flags"))
        {
            if (!detail::AsUnsigned(*v, out.flags)) return false;
        }
        if (const toml::value *v = detail::Find(table, "entity_index"))
        {
            if (!detail::AsUnsigned(*v, out.entity_index)) return false;
        }
        if (const toml::value *v = detail::Find(table, "group_first"))
        {
            if (!detail::AsUnsigned(*v, out.group_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "group_count"))
        {
            if (!detail::AsUnsigned(*v, out.group_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "view_error_scale"))
        {
            if (!detail::AsUnsigned(*v, out.view_error_scale)) return false;
        }
        if (const toml::value *v = detail::Find(table, "descriptor_first"))
        {
            if (!detail::AsUnsigned(*v, out.descriptor_first)) return false;
        }
        return true;
    }

    inline bool ReadClusterCutParams(const toml::value &table, hgl::scene::ssbo::ClusterCutParams &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "addr_work_item"))
        {
            if (!detail::AsUnsigned(*v, out.addr_work_item)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_meta"))
        {
            if (!detail::AsUnsigned(*v, out.addr_meta)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_group"))
        {
            if (!detail::AsUnsigned(*v, out.addr_group)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_descriptor"))
        {
            if (!detail::AsUnsigned(*v, out.addr_descriptor)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_selected"))
        {
            if (!detail::AsUnsigned(*v, out.addr_selected)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_header"))
        {
            if (!detail::AsUnsigned(*v, out.addr_header)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_nf"))
        {
            if (!detail::AsUnsigned(*v, out.addr_nf)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_diag"))
        {
            if (!detail::AsUnsigned(*v, out.addr_diag)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_l2w"))
        {
            if (!detail::AsUnsigned(*v, out.addr_l2w)) return false;
        }
        if (const toml::value *v = detail::Find(table, "addr_wi_count"))
        {
            if (!detail::AsUnsigned(*v, out.addr_wi_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "threshold_bits"))
        {
            if (!detail::AsUnsigned(*v, out.threshold_bits)) return false;
        }
        if (const toml::value *v = detail::Find(table, "selected_capacity"))
        {
            if (!detail::AsUnsigned(*v, out.selected_capacity)) return false;
        }
        if (const toml::value *v = detail::Find(table, "mode_flags"))
        {
            if (!detail::AsUnsigned(*v, out.mode_flags)) return false;
        }
        if (const toml::value *v = detail::Find(table, "work_item_count"))
        {
            if (!detail::AsUnsigned(*v, out.work_item_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "nf_stride"))
        {
            if (!detail::AsUnsigned(*v, out.nf_stride)) return false;
        }
        if (const toml::value *v = detail::Find(table, "near_plane_bits"))
        {
            if (!detail::AsUnsigned(*v, out.near_plane_bits)) return false;
        }
        if (const toml::value *v = detail::Find(table, "eye_x_bits"))
        {
            if (!detail::AsUnsigned(*v, out.eye_x_bits)) return false;
        }
        if (const toml::value *v = detail::Find(table, "eye_y_bits"))
        {
            if (!detail::AsUnsigned(*v, out.eye_y_bits)) return false;
        }
        if (const toml::value *v = detail::Find(table, "eye_z_bits"))
        {
            if (!detail::AsUnsigned(*v, out.eye_z_bits)) return false;
        }
        if (const toml::value *v = detail::Find(table, "view_scale_bits"))
        {
            if (!detail::AsUnsigned(*v, out.view_scale_bits)) return false;
        }
        if (const toml::value *v = detail::Find(table, "l2w_base_row"))
        {
            if (!detail::AsUnsigned(*v, out.l2w_base_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "l2w_capacity"))
        {
            if (!detail::AsUnsigned(*v, out.l2w_capacity)) return false;
        }
        if (const toml::value *v = detail::Find(table, "forward_x_bits"))
        {
            if (!detail::AsUnsigned(*v, out.forward_x_bits)) return false;
        }
        if (const toml::value *v = detail::Find(table, "forward_y_bits"))
        {
            if (!detail::AsUnsigned(*v, out.forward_y_bits)) return false;
        }
        if (const toml::value *v = detail::Find(table, "forward_z_bits"))
        {
            if (!detail::AsUnsigned(*v, out.forward_z_bits)) return false;
        }
        return true;
    }

    inline bool ReadClusterSelectedRow(const toml::value &table, hgl::scene::ssbo::ClusterSelectedRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "instance_row"))
        {
            if (!detail::AsUnsigned(*v, out.instance_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "part_row"))
        {
            if (!detail::AsUnsigned(*v, out.part_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cluster_index"))
        {
            if (!detail::AsUnsigned(*v, out.cluster_index)) return false;
        }
        if (const toml::value *v = detail::Find(table, "descriptor_row"))
        {
            if (!detail::AsUnsigned(*v, out.descriptor_row)) return false;
        }
        return true;
    }

    inline bool ReadClusterVisibleRow(const toml::value &table, hgl::scene::ssbo::ClusterVisibleRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "instance_row"))
        {
            if (!detail::AsUnsigned(*v, out.instance_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "part_row"))
        {
            if (!detail::AsUnsigned(*v, out.part_row)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cluster_index"))
        {
            if (!detail::AsUnsigned(*v, out.cluster_index)) return false;
        }
        if (const toml::value *v = detail::Find(table, "descriptor_row"))
        {
            if (!detail::AsUnsigned(*v, out.descriptor_row)) return false;
        }
        return true;
    }

    inline bool ReadClusterSelectionHeader(const toml::value &table, hgl::scene::ssbo::ClusterSelectionHeader &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "selected_count"))
        {
            if (!detail::AsUnsigned(*v, out.selected_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "visible_count"))
        {
            if (!detail::AsUnsigned(*v, out.visible_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "work_item_count"))
        {
            if (!detail::AsUnsigned(*v, out.work_item_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "overflow_flags"))
        {
            if (!detail::AsUnsigned(*v, out.overflow_flags)) return false;
        }
        if (const toml::value *v = detail::Find(table, "stage"))
        {
            if (!detail::AsUnsigned(*v, out.stage)) return false;
        }
        return true;
    }

    inline bool ReadClusterGeometryBaseRow(const toml::value &table, hgl::scene::ssbo::ClusterGeometryBaseRow &out)
    {
        if (!table.is_table())
            return false;
        if (const toml::value *v = detail::Find(table, "cluster_first"))
        {
            if (!detail::AsUnsigned(*v, out.cluster_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "cluster_count"))
        {
            if (!detail::AsUnsigned(*v, out.cluster_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "group_first"))
        {
            if (!detail::AsUnsigned(*v, out.group_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "group_count"))
        {
            if (!detail::AsUnsigned(*v, out.group_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "descriptor_first"))
        {
            if (!detail::AsUnsigned(*v, out.descriptor_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "bounds_first"))
        {
            if (!detail::AsUnsigned(*v, out.bounds_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "member_first"))
        {
            if (!detail::AsUnsigned(*v, out.member_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "member_count"))
        {
            if (!detail::AsUnsigned(*v, out.member_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "vertex_first"))
        {
            if (!detail::AsUnsigned(*v, out.vertex_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "leaf_count"))
        {
            if (!detail::AsUnsigned(*v, out.leaf_count)) return false;
        }
        if (const toml::value *v = detail::Find(table, "flags"))
        {
            if (!detail::AsUnsigned(*v, out.flags)) return false;
        }
        if (const toml::value *v = detail::Find(table, "triangle_first"))
        {
            if (!detail::AsUnsigned(*v, out.triangle_first)) return false;
        }
        if (const toml::value *v = detail::Find(table, "dgf_first"))
        {
            if (!detail::AsUnsigned(*v, out.dgf_first)) return false;
        }
        return true;
    }

    inline toml::value WriteAmbientEnvInfo(const hgl::scene::AmbientEnvInfo &in)
    {
        toml::table t;
        t["env_tex"] = detail::FromIntegerArray(&in.env_tex.x, 4);
        t["ldr_param"] = detail::FromFloatArray(&in.ldr_param.x, 4);
        t["sh"] = detail::FromVectorArray(&in.sh[0].x, 9, 4);
        return toml::value(std::move(t));
    }

    inline toml::value WriteViewportInfo(const hgl::scene::ViewportInfo &in)
    {
        toml::table t;
        t["ortho_matrix"] = detail::FromFloatArray(&in.ortho_matrix[0][0], 16);
        t["canvas_resolution"] = detail::FromIntegerArray(&in.canvas_resolution.x, 2);
        t["viewport_resolution"] = detail::FromIntegerArray(&in.viewport_resolution.x, 2);
        t["inv_viewport_resolution"] = detail::FromFloatArray(&in.inv_viewport_resolution.x, 2);
        return toml::value(std::move(t));
    }

    inline toml::value WriteColorPalette(const hgl::scene::ColorPalette &in)
    {
        toml::table t;
        t["color"] = detail::FromIntegerArray(in.color, 256);
        return toml::value(std::move(t));
    }

    inline toml::value WriteShadowInfo(const hgl::scene::ShadowInfo &in)
    {
        toml::table t;
        t["shadow_vp"] = detail::FromFloatArray(&in.shadow_vp[0][0], 16);
        t["shadow_params"] = detail::FromFloatArray(&in.shadow_params.x, 4);
        t["shadow_map_size"] = detail::FromFloatArray(&in.shadow_map_size.x, 2);
        t["inv_shadow_map_size"] = detail::FromFloatArray(&in.inv_shadow_map_size.x, 2);
        t["shadow_tex"] = detail::FromIntegerArray(&in.shadow_tex.x, 4);
        t["csm_params"] = detail::FromIntegerArray(&in.csm_params.x, 4);
        {
            toml::array a;
            a.reserve(4);
            for (size_t i = 0; i < 4; ++i)
                a.push_back(toml::value(WriteShadowCascadeInfo(in.cascades[i])));
            t["cascades"] = toml::value(std::move(a));
        }
        return toml::value(std::move(t));
    }

    inline toml::value WriteShadowCascadeInfo(const hgl::scene::ShadowCascadeInfo &in)
    {
        toml::table t;
        t["shadow_vp"] = detail::FromFloatArray(&in.shadow_vp[0][0], 16);
        t["shadow_params"] = detail::FromFloatArray(&in.shadow_params.x, 4);
        t["shadow_map_size"] = detail::FromFloatArray(&in.shadow_map_size.x, 2);
        t["inv_shadow_map_size"] = detail::FromFloatArray(&in.inv_shadow_map_size.x, 2);
        t["shadow_tex"] = detail::FromIntegerArray(&in.shadow_tex.x, 4);
        t["cascade_params"] = detail::FromFloatArray(&in.cascade_params.x, 4);
        t["cache_origin"] = detail::FromFloatArray(&in.cache_origin.x, 4);
        t["cache_offset"] = detail::FromIntegerArray(&in.cache_offset.x, 4);
        t["cache_valid_rect"] = detail::FromIntegerArray(&in.cache_valid_rect.x, 4);
        t["card_depth_tex"] = detail::FromIntegerArray(&in.card_depth_tex.x, 4);
        t["card_owner_tex"] = detail::FromIntegerArray(&in.card_owner_tex.x, 4);
        return toml::value(std::move(t));
    }

    inline toml::value WriteGlobalAddresses(const hgl::scene::GlobalAddresses &in)
    {
        toml::table t;
        t["addr_mesh_draw_params_pool"] = detail::FromInteger(in.addr_mesh_draw_params_pool);
        t["addr_geometry_aabb"] = detail::FromInteger(in.addr_geometry_aabb);
        t["addr_pbr_surface"] = detail::FromInteger(in.addr_pbr_surface);
        t["addr_emissive_surface"] = detail::FromInteger(in.addr_emissive_surface);
        t["addr_transmission_surface"] = detail::FromInteger(in.addr_transmission_surface);
        t["addr_pbr_advanced_surface"] = detail::FromInteger(in.addr_pbr_advanced_surface);
        t["addr_color_palette"] = detail::FromInteger(in.addr_color_palette);
        t["addr_model_template_pool"] = detail::FromInteger(in.addr_model_template_pool);
        t["addr_model_part_pool"] = detail::FromInteger(in.addr_model_part_pool);
        t["addr_instance_custom_data"] = detail::FromInteger(in.addr_instance_custom_data);
        t["addr_meshlet_vertex_pool"] = detail::FromInteger(in.addr_meshlet_vertex_pool);
        t["addr_meshlet_triangle_pool"] = detail::FromInteger(in.addr_meshlet_triangle_pool);
        t["addr_cluster_meta_pool"] = detail::FromInteger(in.addr_cluster_meta_pool);
        t["addr_cluster_descriptor_pool"] = detail::FromInteger(in.addr_cluster_descriptor_pool);
        t["addr_cluster_bounds_pool"] = detail::FromInteger(in.addr_cluster_bounds_pool);
        t["addr_cluster_group_pool"] = detail::FromInteger(in.addr_cluster_group_pool);
        t["addr_cluster_member_pool"] = detail::FromInteger(in.addr_cluster_member_pool);
        t["addr_cluster_dgf_block_pool"] = detail::FromInteger(in.addr_cluster_dgf_block_pool);
        t["addr_cluster_geometry_base_pool"] = detail::FromInteger(in.addr_cluster_geometry_base_pool);
        t["addr_viewport"] = detail::FromInteger(in.addr_viewport);
        t["addr_bone_matrix_pool"] = detail::FromInteger(in.addr_bone_matrix_pool);
        t["addr_spline_curve_pool"] = detail::FromInteger(in.addr_spline_curve_pool);
        t["addr_spline_section_pool"] = detail::FromInteger(in.addr_spline_section_pool);
        return toml::value(std::move(t));
    }

    inline toml::value WriteWorldAddresses(const hgl::scene::WorldAddresses &in)
    {
        toml::table t;
        t["addr_camera_info"] = detail::FromInteger(in.addr_camera_info);
        t["addr_shadow"] = detail::FromInteger(in.addr_shadow);
        t["addr_entity_gpu"] = detail::FromInteger(in.addr_entity_gpu);
        t["addr_l2w"] = detail::FromInteger(in.addr_l2w);
        t["addr_entity_render_ids"] = detail::FromInteger(in.addr_entity_render_ids);
        t["addr_lights"] = detail::FromInteger(in.addr_lights);
        t["addr_ambient_env"] = detail::FromInteger(in.addr_ambient_env);
        t["addr_model_expansion"] = detail::FromInteger(in.addr_model_expansion);
        t["addr_meshlet_work_items"] = detail::FromInteger(in.addr_meshlet_work_items);
        t["addr_meshlet_work_item_count"] = detail::FromInteger(in.addr_meshlet_work_item_count);
        t["addr_hzb_depth"] = detail::FromInteger(in.addr_hzb_depth);
        t["hzb_width"] = detail::FromInteger(in.hzb_width);
        t["hzb_height"] = detail::FromInteger(in.hzb_height);
        t["hzb_mip_count"] = detail::FromInteger(in.hzb_mip_count);
        t["hzb_reserved"] = detail::FromInteger(in.hzb_reserved);
        t["addr_cull_diagnostic"] = detail::FromInteger(in.addr_cull_diagnostic);
        t["cull_diagnostic_capacity"] = detail::FromInteger(in.cull_diagnostic_capacity);
        t["cull_diagnostic_reserved"] = detail::FromInteger(in.cull_diagnostic_reserved);
        t["addr_bone_offset_out"] = detail::FromInteger(in.addr_bone_offset_out);
        return toml::value(std::move(t));
    }

    inline toml::value WriteLightRow(const hgl::scene::LightRow &in)
    {
        toml::table t;
        t["type"] = detail::FromInteger(in.type);
        t["flags"] = detail::FromInteger(in.flags);
        t["direction_intensity"] = detail::FromFloatArray(&in.direction_intensity.x, 4);
        t["color_angle"] = detail::FromFloatArray(&in.color_angle.x, 4);
        t["shadow_kind"] = detail::FromInteger(in.shadow_kind);
        t["shadow_index"] = detail::FromInteger(in.shadow_index);
        return toml::value(std::move(t));
    }

    inline toml::value WriteInstanceTransformRow(const hgl::scene::ssbo::InstanceTransformRow &in)
    {
        toml::table t;
        t["position"] = detail::FromFloatArray(in.position, 3);
        t["rotation"] = detail::FromFloatArray(in.rotation, 4);
        t["scale"] = detail::FromFloatArray(in.scale, 3);
        t["pixel_size"] = detail::FromFloatArray(in.pixel_size, 2);
        t["texture_layer"] = detail::FromInteger(in.texture_layer);
        t["flags"] = detail::FromInteger(in.flags);
        return toml::value(std::move(t));
    }

    inline toml::value WritePBRSurfaceRow(const hgl::scene::ssbo::PBRSurfaceRow &in)
    {
        toml::table t;
        t["base_color"] = detail::FromFloatArray(&in.base_color.x, 4);
        t["metallic"] = detail::FromFloat(in.metallic);
        t["roughness"] = detail::FromFloat(in.roughness);
        t["normal_scale"] = detail::FromFloat(in.normal_scale);
        t["fresnel"] = detail::FromFloat(in.fresnel);
        return toml::value(std::move(t));
    }

    inline toml::value WriteEmissiveSurfaceRow(const hgl::scene::ssbo::EmissiveSurfaceRow &in)
    {
        toml::table t;
        t["color"] = detail::FromFloatArray(&in.color.x, 4);
        return toml::value(std::move(t));
    }

    inline toml::value WriteTransmissionSurfaceRow(const hgl::scene::ssbo::TransmissionSurfaceRow &in)
    {
        toml::table t;
        t["trans_color"] = detail::FromInteger(in.trans_color);
        return toml::value(std::move(t));
    }

    inline toml::value WritePBRAdvancedSurfaceRow(const hgl::scene::ssbo::PBRAdvancedSurfaceRow &in)
    {
        toml::table t;
        t["base_color"] = detail::FromFloatArray(&in.base_color.x, 4);
        t["metallic"] = detail::FromFloat(in.metallic);
        t["roughness"] = detail::FromFloat(in.roughness);
        t["normal_scale"] = detail::FromFloat(in.normal_scale);
        t["fresnel"] = detail::FromFloat(in.fresnel);
        t["clearcoat"] = detail::FromFloat(in.clearcoat);
        t["clearcoat_roughness"] = detail::FromFloat(in.clearcoat_roughness);
        t["sheen_roughness"] = detail::FromFloat(in.sheen_roughness);
        t["anisotropy"] = detail::FromFloat(in.anisotropy);
        t["sheen_color"] = detail::FromInteger(in.sheen_color);
        t["subsurface_power"] = detail::FromFloat(in.subsurface_power);
        t["thickness"] = detail::FromFloat(in.thickness);
        return toml::value(std::move(t));
    }

    inline toml::value WriteModelTemplateRow(const hgl::scene::ssbo::ModelTemplateRow &in)
    {
        toml::table t;
        t["part_offset"] = detail::FromInteger(in.part_offset);
        t["part_count"] = detail::FromInteger(in.part_count);
        t["lod_proxy_template_ids"] = detail::FromIntegerArray(in.lod_proxy_template_ids, 3);
        t["lod_screen_ratios"] = detail::FromFloatArray(in.lod_screen_ratios, 3);
        t["shadow_proxy_template_id"] = detail::FromInteger(in.shadow_proxy_template_id);
        t["flags"] = detail::FromInteger(in.flags);
        t["part_bucket_count"] = detail::FromInteger(in.part_bucket_count);
        t["shading_group_count"] = detail::FromInteger(in.shading_group_count);
        t["local_bound_center_radius"] = detail::FromFloatArray(&in.local_bound_center_radius.x, 4);
        t["local_bound_extents"] = detail::FromFloatArray(&in.local_bound_extents.x, 4);
        t["template_generation"] = detail::FromInteger(in.template_generation);
        return toml::value(std::move(t));
    }

    inline toml::value WriteModelPartRow(const hgl::scene::ssbo::ModelPartRow &in)
    {
        toml::table t;
        t["local_matrix"] = detail::FromFloatArray(&in.local_matrix[0][0], 16);
        t["aabb_center_radius"] = detail::FromFloatArray(&in.aabb_center_radius.x, 4);
        t["aabb_extents"] = detail::FromFloatArray(&in.aabb_extents.x, 4);
        t["geometry_id"] = detail::FromInteger(in.geometry_id);
        t["material_id"] = detail::FromInteger(in.material_id);
        t["part_flags"] = detail::FromInteger(in.part_flags);
        t["bucket_slot"] = detail::FromInteger(in.bucket_slot);
        t["texture_id"] = detail::FromInteger(in.texture_id);
        t["shading_group"] = detail::FromInteger(in.shading_group);
        t["meshlet_offset"] = detail::FromInteger(in.meshlet_offset);
        t["meshlet_count"] = detail::FromInteger(in.meshlet_count);
        return toml::value(std::move(t));
    }

    inline toml::value WriteModelExpansionArena(const hgl::scene::ModelExpansionArena &in)
    {
        toml::table t;
        t["flags"] = detail::FromInteger(in.flags);
        t["l2w_base_row"] = detail::FromInteger(in.l2w_base_row);
        t["l2w_row_capacity"] = detail::FromInteger(in.l2w_row_capacity);
        t["bucket_base_count"] = detail::FromInteger(in.bucket_base_count);
        t["bucket_base_addr"] = detail::FromInteger(in.bucket_base_addr);
        t["prev_l2w_base_row"] = detail::FromInteger(in.prev_l2w_base_row);
        t["custom_data_addr"] = detail::FromInteger(in.custom_data_addr);
        t["group_bucket_base_addr"] = detail::FromInteger(in.group_bucket_base_addr);
        t["part_history_read_addr"] = detail::FromInteger(in.part_history_read_addr);
        t["part_history_write_addr"] = detail::FromInteger(in.part_history_write_addr);
        t["late_meshlet_work_items_addr"] = detail::FromInteger(in.late_meshlet_work_items_addr);
        t["late_meshlet_work_item_count_addr"] = detail::FromInteger(in.late_meshlet_work_item_count_addr);
        t["late_l2w_base_row"] = detail::FromInteger(in.late_l2w_base_row);
        t["history_flags"] = detail::FromInteger(in.history_flags);
        t["late_instance_sector_offset"] = detail::FromInteger(in.late_instance_sector_offset);
        t["shadow_l2w_base_row"] = detail::FromInteger(in.shadow_l2w_base_row);
        t["cluster_lod_early_addr"] = detail::FromInteger(in.cluster_lod_early_addr);
        t["cluster_lod_late_addr"] = detail::FromInteger(in.cluster_lod_late_addr);
        t["batch_entity_desc_addr"] = detail::FromInteger(in.batch_entity_desc_addr);
        t["batch_matrix_addr"] = detail::FromInteger(in.batch_matrix_addr);
        t["batch_matrix_capacity"] = detail::FromInteger(in.batch_matrix_capacity);
        t["batch_padding"] = detail::FromInteger(in.batch_padding);
        return toml::value(std::move(t));
    }

    inline toml::value WriteInstanceCustomData(const hgl::scene::ssbo::InstanceCustomData &in)
    {
        toml::table t;
        t["custom_color"] = detail::FromFloatArray(&in.custom_color.x, 4);
        return toml::value(std::move(t));
    }

    inline toml::value WriteMeshletDescriptorRow(const hgl::scene::ssbo::MeshletDescriptorRow &in)
    {
        toml::table t;
        t["vertex_offset"] = detail::FromInteger(in.vertex_offset);
        t["triangle_offset"] = detail::FromInteger(in.triangle_offset);
        t["bounds_index"] = detail::FromInteger(in.bounds_index);
        t["packed_counts"] = detail::FromInteger(in.packed_counts);
        return toml::value(std::move(t));
    }

    inline toml::value WriteMeshletBoundsRow(const hgl::scene::ssbo::MeshletBoundsRow &in)
    {
        toml::table t;
        t["center_radius"] = detail::FromFloatArray(&in.center_radius.x, 4);
        t["cone_apex"] = detail::FromFloatArray(in.cone_apex, 3);
        t["cone_axis_cutoff_packed"] = detail::FromInteger(in.cone_axis_cutoff_packed);
        return toml::value(std::move(t));
    }

    inline toml::value WriteMeshletVertexRow(const hgl::scene::ssbo::MeshletVertexRow &in)
    {
        toml::table t;
        t["vertex_index"] = detail::FromInteger(in.vertex_index);
        return toml::value(std::move(t));
    }

    inline toml::value WriteMeshletTriangleRow(const hgl::scene::ssbo::MeshletTriangleRow &in)
    {
        toml::table t;
        t["packed_indices"] = detail::FromInteger(in.packed_indices);
        return toml::value(std::move(t));
    }

    inline toml::value WriteDgfBlockRow(const hgl::scene::ssbo::DgfBlockRow &in)
    {
        toml::table t;
        t["words"] = detail::FromIntegerArray(in.words, 32);
        return toml::value(std::move(t));
    }

    inline toml::value WriteMeshletWorkItem(const hgl::scene::ssbo::MeshletWorkItem &in)
    {
        toml::table t;
        t["instance_row"] = detail::FromInteger(in.instance_row);
        t["part_row"] = detail::FromInteger(in.part_row);
        t["geometry_id"] = detail::FromInteger(in.geometry_id);
        t["meshlet_first"] = detail::FromInteger(in.meshlet_first);
        t["meshlet_count"] = detail::FromInteger(in.meshlet_count);
        t["material_variant"] = detail::FromInteger(in.material_variant);
        t["meshlet_flags"] = detail::FromInteger(in.meshlet_flags);
        t["entity_index"] = detail::FromInteger(in.entity_index);
        return toml::value(std::move(t));
    }

    inline toml::value WriteClusterMetaRow(const hgl::scene::ssbo::ClusterMetaRow &in)
    {
        toml::table t;
        t["owner_group"] = detail::FromInteger(in.owner_group);
        t["refined_group"] = detail::FromInteger(in.refined_group);
        t["depth_flags"] = detail::FromInteger(in.depth_flags);
        return toml::value(std::move(t));
    }

    inline toml::value WriteClusterGroupRow(const hgl::scene::ssbo::ClusterGroupRow &in)
    {
        toml::table t;
        t["center_radius"] = detail::FromFloatArray(&in.center_radius.x, 4);
        t["error_ext"] = detail::FromFloatArray(&in.error_ext.x, 4);
        t["depth"] = detail::FromInteger(in.depth);
        t["member_first"] = detail::FromInteger(in.member_first);
        t["member_count"] = detail::FromInteger(in.member_count);
        t["flags"] = detail::FromInteger(in.flags);
        return toml::value(std::move(t));
    }

    inline toml::value WriteClusterMemberRow(const hgl::scene::ssbo::ClusterMemberRow &in)
    {
        toml::table t;
        t["cluster_index"] = detail::FromInteger(in.cluster_index);
        return toml::value(std::move(t));
    }

    inline toml::value WriteClusterWorkItem(const hgl::scene::ssbo::ClusterWorkItem &in)
    {
        toml::table t;
        t["instance_row"] = detail::FromInteger(in.instance_row);
        t["part_row"] = detail::FromInteger(in.part_row);
        t["geometry_id"] = detail::FromInteger(in.geometry_id);
        t["cluster_first"] = detail::FromInteger(in.cluster_first);
        t["cluster_count"] = detail::FromInteger(in.cluster_count);
        t["material_variant"] = detail::FromInteger(in.material_variant);
        t["flags"] = detail::FromInteger(in.flags);
        t["entity_index"] = detail::FromInteger(in.entity_index);
        t["group_first"] = detail::FromInteger(in.group_first);
        t["group_count"] = detail::FromInteger(in.group_count);
        t["view_error_scale"] = detail::FromInteger(in.view_error_scale);
        t["descriptor_first"] = detail::FromInteger(in.descriptor_first);
        return toml::value(std::move(t));
    }

    inline toml::value WriteClusterCutParams(const hgl::scene::ssbo::ClusterCutParams &in)
    {
        toml::table t;
        t["addr_work_item"] = detail::FromInteger(in.addr_work_item);
        t["addr_meta"] = detail::FromInteger(in.addr_meta);
        t["addr_group"] = detail::FromInteger(in.addr_group);
        t["addr_descriptor"] = detail::FromInteger(in.addr_descriptor);
        t["addr_selected"] = detail::FromInteger(in.addr_selected);
        t["addr_header"] = detail::FromInteger(in.addr_header);
        t["addr_nf"] = detail::FromInteger(in.addr_nf);
        t["addr_diag"] = detail::FromInteger(in.addr_diag);
        t["addr_l2w"] = detail::FromInteger(in.addr_l2w);
        t["addr_wi_count"] = detail::FromInteger(in.addr_wi_count);
        t["threshold_bits"] = detail::FromInteger(in.threshold_bits);
        t["selected_capacity"] = detail::FromInteger(in.selected_capacity);
        t["mode_flags"] = detail::FromInteger(in.mode_flags);
        t["work_item_count"] = detail::FromInteger(in.work_item_count);
        t["nf_stride"] = detail::FromInteger(in.nf_stride);
        t["near_plane_bits"] = detail::FromInteger(in.near_plane_bits);
        t["eye_x_bits"] = detail::FromInteger(in.eye_x_bits);
        t["eye_y_bits"] = detail::FromInteger(in.eye_y_bits);
        t["eye_z_bits"] = detail::FromInteger(in.eye_z_bits);
        t["view_scale_bits"] = detail::FromInteger(in.view_scale_bits);
        t["l2w_base_row"] = detail::FromInteger(in.l2w_base_row);
        t["l2w_capacity"] = detail::FromInteger(in.l2w_capacity);
        t["forward_x_bits"] = detail::FromInteger(in.forward_x_bits);
        t["forward_y_bits"] = detail::FromInteger(in.forward_y_bits);
        t["forward_z_bits"] = detail::FromInteger(in.forward_z_bits);
        return toml::value(std::move(t));
    }

    inline toml::value WriteClusterSelectedRow(const hgl::scene::ssbo::ClusterSelectedRow &in)
    {
        toml::table t;
        t["instance_row"] = detail::FromInteger(in.instance_row);
        t["part_row"] = detail::FromInteger(in.part_row);
        t["cluster_index"] = detail::FromInteger(in.cluster_index);
        t["descriptor_row"] = detail::FromInteger(in.descriptor_row);
        return toml::value(std::move(t));
    }

    inline toml::value WriteClusterVisibleRow(const hgl::scene::ssbo::ClusterVisibleRow &in)
    {
        toml::table t;
        t["instance_row"] = detail::FromInteger(in.instance_row);
        t["part_row"] = detail::FromInteger(in.part_row);
        t["cluster_index"] = detail::FromInteger(in.cluster_index);
        t["descriptor_row"] = detail::FromInteger(in.descriptor_row);
        return toml::value(std::move(t));
    }

    inline toml::value WriteClusterSelectionHeader(const hgl::scene::ssbo::ClusterSelectionHeader &in)
    {
        toml::table t;
        t["selected_count"] = detail::FromInteger(in.selected_count);
        t["visible_count"] = detail::FromInteger(in.visible_count);
        t["work_item_count"] = detail::FromInteger(in.work_item_count);
        t["overflow_flags"] = detail::FromInteger(in.overflow_flags);
        t["stage"] = detail::FromInteger(in.stage);
        return toml::value(std::move(t));
    }

    inline toml::value WriteClusterGeometryBaseRow(const hgl::scene::ssbo::ClusterGeometryBaseRow &in)
    {
        toml::table t;
        t["cluster_first"] = detail::FromInteger(in.cluster_first);
        t["cluster_count"] = detail::FromInteger(in.cluster_count);
        t["group_first"] = detail::FromInteger(in.group_first);
        t["group_count"] = detail::FromInteger(in.group_count);
        t["descriptor_first"] = detail::FromInteger(in.descriptor_first);
        t["bounds_first"] = detail::FromInteger(in.bounds_first);
        t["member_first"] = detail::FromInteger(in.member_first);
        t["member_count"] = detail::FromInteger(in.member_count);
        t["vertex_first"] = detail::FromInteger(in.vertex_first);
        t["leaf_count"] = detail::FromInteger(in.leaf_count);
        t["flags"] = detail::FromInteger(in.flags);
        t["triangle_first"] = detail::FromInteger(in.triangle_first);
        t["dgf_first"] = detail::FromInteger(in.dgf_first);
        return toml::value(std::move(t));
    }

} // namespace hgl::scene::generated
