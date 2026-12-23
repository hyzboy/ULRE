#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/CoreType.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/render/contracts/BufferAnnotation.h>
#include <cstdint>

namespace hgl::scene
{
    /**
     * 全局地址表（**无绑定无集**）：本表是 SSBO，基址经 pc_root.addr_global_addresses 下发
     *（GLSL：#define global_addresses GlobalAddressesRef(pc_root.addr_global_addresses)），
     * 表内字段即「全局 / 长期有效」数据的 64 位 BDA 设备地址，着色器按需解引用。
     *
     * 全局地址表为设备稳定单份；pc_root 指向该表地址。
     *
     * 地址归口口径（三档，定稿见 doc/world-addresses-and-camera-model-plan.md）：
     *   ① **跨世界共享的资源池** → 本表（MeshDrawParams 池、PBR/Emissive/Transmission 行池、
     *      调色板、viewport）；
     *   ② **世界私有的观察者 / 状态** → 世界表 `WorldAddresses`（相机行、实体行表、实体 4-ID 表、
     *      L2W、光源行、影子数据、环境光块）——**不得再放进本表**；
     *   ③ **每批 / 每材质 / 本字体** → pc_root（同一帧内逐批不同，一张标量表装不下，
     *      见 RootAddressPush.h）。
     * 硬规矩：本表内出现世界私有地址 = 回归（配归属契约门）。
     */
    struct HGL_SSBO_BDA GlobalAddresses
    {
        // ── 全局字段：对所有帧槽相同（池基址 / 长期有效数据的地址）──
        uint64_t addr_mesh_draw_params_pool = 0;   // MeshDrawParams 池/arena 基址（本批那一块见 pc_root.addr_batch_mesh_draw_params）
        uint64_t addr_geometry_aabb = 0;           // GeometryAABB 池基址（**与 MeshDrawParams 同 ID 索引**：行号 = geometry_id）
        uint64_t addr_pbr_surface = 0;
        uint64_t addr_emissive_surface = 0;
        uint64_t addr_transmission_surface = 0;
        uint64_t addr_pbr_advanced_surface = 0;
        uint64_t addr_color_palette = 0;
        uint64_t addr_model_template_pool = 0;        // 模型模板池基址（行号 = template_id，见 ModelTemplateRows.h；行 0 哨兵）
        uint64_t addr_model_part_pool = 0;            // 模型部件池基址（行号 = part_offset..+part_count-1；与模板池同族 BDA 只读）
        uint64_t addr_instance_custom_data = 0;       // T6.2 实例自定义数据池基址（行号 = custom_data_index；行 0 哨兵）
        uint64_t addr_meshlet_vertex_pool = 0;        // Meshlet 局部顶点映射池基址
        uint64_t addr_meshlet_triangle_pool = 0;      // Meshlet 打包三角形池基址
uint64_t addr_cluster_meta_pool = 0;          // C1：Cluster DAG 元信息池基址（行号 = 稳定 cluster ID）
uint64_t addr_cluster_descriptor_pool = 0;    // C1：全量 cluster 描述符池基址（行号 = 稳定 cluster ID）
uint64_t addr_cluster_bounds_pool = 0;        // C1：全量 cluster 包围体池基址（行号 = 稳定 cluster ID）
uint64_t addr_cluster_group_pool = 0;         // C1：group 池基址（行号 = group ID）
uint64_t addr_cluster_member_pool = 0;        // C1：group 成员池基址
uint64_t addr_cluster_dgf_block_pool = 0;     // DGF：128B DGF 块池基址（行号 = 几何内局部 cluster 下标）
uint64_t addr_cluster_geometry_base_pool = 0;  // C3-W5：**一号双表**（与 MeshDrawParams 同 ID 索引）
        //   行号 = geometry_id，一行汇总该几何 Cluster DAG 六张池表的基址偏移与计数，
        //   供「工作项生成内核」按 geometry_id 查表填 ClusterWorkItem 的绝对基址段。
        //   只读、跨世界共享（资产侧数据）⇒ 归本表；可写的 selected/header 等世界状态**不得**入此表。

        // ── 每帧槽字段：地址随帧槽变化（buffer 每帧不同）──
        // 注：viewport 是**单份 buffer**（内容按 pass/RT 覆盖写、地址恒定）⇒ 全帧槽同址。
        // sky / shadow 已按 C2 迁出本表（随世界，进 WorldAddresses：每世界指向自己的 profile）
        // ⇒ **本表不得再出现世界私有地址**（归属契约门 S.global-addresses-field-ownership）。
        uint64_t addr_viewport = 0;
        uint64_t addr_bone_matrix_pool = 0;       // Phase 3：GPU 蒙皮矩阵池基址（行 = bone_palette_offset + joint）
        uint64_t addr_spline_curve_pool = 0;      // 设备共享 Spline 描述池：行 0 哨兵，其余按批引用。
        uint64_t addr_spline_section_pool = 0;    // 设备共享 Spline 局部段池：描述行指向已证有效连续区间。
    };

    /// 全局地址表单份：稳定池地址共享，不再按帧槽复制。
    inline constexpr uint32_t kGlobalAddressesSlotCount = 1u;

    /// 槽步长：**上界**，不是 sizeof —— 表内每个槽占这么多字节，槽地址 = 基址 + 槽号*步长。
    /// 取整到 16B 对齐（buffer_reference_align=16）；留出余量，后续往表里加字段不用改步长。
    /// 追加 Spline 双池地址后为 184B（新字段位于 168/176）；
    /// 保持 192 步长（16B 对齐并留扩展余量）。
    inline constexpr uint32_t kGlobalAddressesSlotStride = 192;

    static_assert(sizeof(GlobalAddresses) <= kGlobalAddressesSlotStride,
                  "GlobalAddresses 超过单槽容量（改 kGlobalAddressesSlotStride 并同步 GLSL 块）");
    static_assert(kGlobalAddressesSlotStride % 16 == 0,
                  "槽步长必须 16B 对齐（buffer_reference_align=16 的取址要求）");

}
