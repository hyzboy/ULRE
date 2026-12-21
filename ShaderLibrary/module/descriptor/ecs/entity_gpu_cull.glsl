#version 460
// @ulre begin
// @ulre name entity_gpu_cull
// ⚠ `ULRE_ARENA_PASSES` 必须与 C++ `GPUCullSystem::kArenaPasses` 同值 —— 现在两端
//   都由 ShaderConstGen 生成的 contract/engine_constants.glsl 提供（真源
//   inc/hgl/shader/contract/GpuCullContract.h），本文件不再写数字。批行/计数的块行数
//   经 push constant 下发（`pc.batch_block_stride`），不在此硬编码。
// @ulre kind Utility
// @ulre priority 0
// @ulre uses descriptor_macros
// @ulre uses scene_ubo
// @ulre uses entity_gpu
// @ulre uses render_item_resolve
// @ulre end
// GPU 视锥剔除着色器（T3d-1a；T3d-3a 判据修正；T3f-2 形态 B gather 输出）
// 输入：实体行表（枚举源，Active/Visible 位）+ 实体 4-ID 表（池口径 id 唯一来源）
//       L2W 矩阵池（世界私有）/ 相机（世界私有）/ GeometryAABB + MeshDrawParams 池（全局）
// 输出：可见实体索引表（形态 A 回灌读）+ 幸存计数；
//       另按幸存 slot gather 写 per-batch 行表：**T5 起分为两套编号空间** ——
//       命令空间（ICB 与 cmds 表，按**素材桶**、一条命令承载整桶实例）与
//       实例空间（l2w_index 与 mtl 行，按**幸存实例**逐行）。详见写行处的契约注释。
//       **全部字段读真源、零复制**（X 从 MeshDrawParams 池行现算；材质两位来自
//       实体 4-ID 表；阴影两位来自实体行事实位——collect 按 CPU D3 同式归一上行，
//       gather 逐字节照抄，T3h 起 guard 不再要求阴影全默认）。
//
// ⚠ `#version` 必须在**第 1 行**：引擎 GLSLCompiler 插件按"第 1 行是否 #version"
// 决定是否注入版本头，`@ulre` 注释块把它挤下去 ⇒ 注入后出现第二个 #version ⇒
// `'#version' : must occur first in shader`。
#extension GL_EXT_buffer_reference : enable
#extension GL_EXT_scalar_block_layout : enable
#extension GL_ARB_gpu_shader_int64 : enable
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : enable
#extension GL_GOOGLE_include_directive : enable
#extension GL_EXT_shader_explicit_arithmetic_types_int8 : enable

#include "contract/descriptor_macros.glsl"
#include "contract/engine_constants.glsl"   // ULRE_ARENA_PASSES / TOPOLOGY_*（契约头生成物）
#include "module/cull/cull_diagnostic_stage.glsl"
#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/descriptor/ecs/entity_gpu.glsl"
#include "module/descriptor/ssbo/meshlet_work_item.glsl"
#include "module/descriptor/ssbo/model_batch_classify.glsl"
#include "module/descriptor/ssbo/cluster_geometry_base_row.glsl"
#include "module/cluster/cluster_lod_selection.glsl"
#include "module/cull/hzb_cull.glsl"

// Push constants（per-dispatch，由引擎设置）
// ⚠ 与 C++ `CullPushConstants` **逐字段同序同型**（u64 全部前置，u32 收尾）：
// 布局漂移 = 读错字段 = 静默剔错（§8.2b③；push constant 不经描述符 schema，门抓不到）。
layout(push_constant) uniform PushConstants
{
    uint64_t addr_world_addresses;   // 世界地址表基址（本帧槽）
    uint64_t addr_global_addresses;  // 全局地址表基址
    uint64_t visible_indices_addr;   // 可见实体索引表（形态 A 回灌读；两档恒写）
    uint64_t indirect_commands_addr; // icb（VkDrawMeshTasksIndirectCommandEXT ×12B）
    uint64_t l2w_out_addr;           // per-batch l2w_index 表（u32×4B/行）
    uint64_t cmds_out_addr;          // per-batch mesh 参数表（MeshDrawCommand 8B/行）
    uint64_t mtl_out_addr;           // per-batch 材质行表（MaterialInstanceAddresses 24B/行）
    uint64_t draw_count_addr;        // 幸存计数
    uint64_t batch_tag_addr;         // T3i：批标签数组（当前帧槽；0xFFFFFFFF = 不属任何接管批）
    uint64_t batch_info_addr;        // T3i：批分区表（BatchInfoRow × batch_count）
    uint64_t batch_counter_addr;     // T3i：每批计数（[b] = 本批幸存数；[batch_count] = overflow）
    uint64_t bone_offset_out_addr;   // Phase 3：逐实例骨骼调色板偏移输出（u32×4B/行）
    uint   entity_count;             // 实体总数
    uint   max_visible_count;        // 幸存表容量上限
    uint   camera_row;               // 本 pass 活跃相机行号（与 pc_root.camera_row 同式）
    uint   batch_count;              // T3i：本帧主帧批数（0 = 无接管批）
    uint   batch_block_stride;       // T4c2：批行/计数每 pass 块的行数（= C++ kBatchBlockStride）
    uint   batch_count_shadow;       // 本帧阴影批数（0 = 无阴影接管批）
    uint   cull_phase_mode;           // SinglePhase / TwoPhaseEarly / TwoPhaseLate
    uint   active_output_stream;      // MainEarly / Shadow / MainLate
} pc;

// 世界地址表（通过 push constant 访问，覆盖 scene_ubo.glsl 里的定义）
#undef world_addresses
#undef global_addresses
#undef camera
#define world_addresses WorldAddressesRef(pc.addr_world_addresses)
#define global_addresses GlobalAddressesRef(pc.addr_global_addresses)
// camera 宏：与材质侧 `pc_root.camera_row` 同口径（行号 = 相机槽 × 帧槽总数 + 帧槽，
// 由 CPU `ECSContext::GetActiveCameraRow()` 算好下发）。写死 0 会读到别的相机的视锥。
#define camera CameraInfoBufferRef(world_addresses.addr_camera_info).cameras[pc.camera_row]

#include "module/cull/cull_diagnostic_record.glsl"

struct CullDiagnosticHZBData
{
    uint mip;
    uvec4 screen_texel_bounds;
    float nearest_depth;
    float extreme_depth;
    uint sampled;
};

CullDiagnosticHZBData empty_cull_diagnostic_hzb_data()
{
    return CullDiagnosticHZBData(0u, uvec4(0u), 1.0, 0.0, 0u);
}

CullDiagnosticGPURecordData make_cull_diagnostic_record(
    const uint entity_index,
    const uint entity_generation,
    const uint template_id,
    const uint part_row,
    const uint geometry_id,
    const uint evaluated_stage_mask,
    const uint rejected_stage_mask,
    const uint meshlet_row,
    const CullDiagnosticHZBData hzb_data)
{
    return CullDiagnosticGPURecordData(
        entity_index,
        entity_generation,
        template_id,
        part_row,
        geometry_id,
        evaluated_stage_mask,
        rejected_stage_mask,
        meshlet_row,
        hzb_data.mip,
        hzb_data.screen_texel_bounds.x,
        hzb_data.screen_texel_bounds.y,
        hzb_data.screen_texel_bounds.z,
        hzb_data.screen_texel_bounds.w,
        hzb_data.nearest_depth,
        hzb_data.extreme_depth,
        pack_hzb_sampled_phase(hzb_data.sampled, pc.cull_phase_mode & 0xFFu));
}

// 实体 4-ID 表的行镜像（T3d-3a）：**复用** RenderItemResolve.glsl 的 `RenderItemDescriptor`
// struct + `RenderItemBufferRef`（16 B uvec4 形状的唯一真源，不另造同类结构/镜像）。
// （2026-10-14：该模块只余形状定义，不再有引用 `world_addresses` 宏的函数体 ⇒
//  include 位置不再受宏展开时机约束；此前 "必须在上面的 pc 覆盖之后" 的告诫随解析函数一并作废。）
#include "module/utility/render_item_resolve.glsl"
#include "module/descriptor/ssbo/model_template_row.glsl"
#include "module/descriptor/ssbo/model_part_row.glsl"
#include "module/descriptor/ssbo/model_expansion_arena.glsl"
#include "module/descriptor/ssbo/instance_custom_data.glsl"

// 行数组本体（与世界 RenderItemBufferRef 同结构、不同索引空间：这里按 EntityID.index）
#define entity_render_ids RenderItemBufferRef(world_addresses.addr_entity_render_ids).items

// L2W 矩阵池（世界级访问，按帧槽切份）
layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer LocalToWorldDataRef
{
    mat4 mats[];
};
#define l2w_world LocalToWorldDataRef(world_addresses.addr_l2w)

// L2W 写入视图（T3.1 展开段）：与上面同址，仅去掉 readonly + 用统一 ref 名。
layout(buffer_reference, scalar, buffer_reference_align=16) buffer LocalToWorldWriteRef
{
    mat4 mats[];
};
#define l2w_world_write LocalToWorldWriteRef(world_addresses.addr_l2w)

// 几何 AABB 池（全局）
layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer GeometryAABBDataRef
{
    vec4 center_extents[];  // xyz=center, w=外接球半径（<0 ⇒ 始终可见哨兵）; xyz=extents（连续存储）
};
#define geometry_aabbs GeometryAABBDataRef(global_addresses.addr_geometry_aabb)

// MeshDrawParams 池行镜像（T3f-2）：**只镜像头部前 9 字段**（X 列表 offset 0..32 连续，
// 算组数只读 is_indexed/index_count/vertex_count）；尾部 11×uint64 地址与实例参数不进镜像。
// 步长必须 ==144（池行 sizeof 契约）⇒ scalar layout 下用显式 `_pad[108]` 填回
//（entity_gpu 镜像同纪律：GLSL 不隐式补 alignas，§7.6；9×4=36 载荷 + 108 填充 = 144）。
// ⚠ 与 X 列表 `HGL_MESH_DRAW_PARAMS_FIELD_LIST` 前 9 项逐字段同序同型，由门用例
// `E.mesh-draw-params-head-parity` 对拍兜底 —— 改 X 列表必须同步本镜像。
struct MeshDrawParamsHeadData
{
    uint index_base;
    uint vertex_base;
    uint is_indexed;
    uint index_count;
    uint vertex_count;
    uint data_index_count;
    uint data_vertex_count;
    float char_height;
    uint first_instance;
    uint8_t _pad[108];
};

layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer MeshDrawParamsHeadRef
{
    MeshDrawParamsHeadData rows[];
};
#define mesh_draw_params_pool MeshDrawParamsHeadRef(global_addresses.addr_mesh_draw_params_pool).rows

// ── T3.1：GPU 模型模板/部件池 ────────────────────────────────────────────────
// 模板池行号 = template_id（行 0 = 非法哨兵）；模板行给 part_offset/part_count，
// 部件池按 part_offset..+part_count-1 连续排布（见 ModelTemplateRows.h）。
// 两张池都是**全局只读 BDA**，逐帧稳定 ⇒ shader 侧无任何 CPU 往返。
#define model_templates ModelTemplateRowBufferRef(global_addresses.addr_model_template_pool).templates
#define model_parts     ModelPartRowBufferRef(global_addresses.addr_model_part_pool).parts

// 展开竞技场（T3.1/C3c）：每帧槽 × pass 一份独立 slice。
// world.addr_model_expansion 指向 frame slot 的 pass-0 起点，其 batch_padding
// 保存 pass 切片步长；pass N 的 header 位于 base + N * stride。
uint64_t model_expansion_arena_addr(const uint pass_index)
{
    uint64_t base = world_addresses.addr_model_expansion;
    if (base == 0ul || pass_index == 0u)
        return base;
    ModelExpansionArenaData base_arena = ModelExpansionArenaRef(base).arena;
    uint64_t stride = uint64_t(base_arena.batch_padding);
    if (stride == 0ul)
        return base;
    return base + uint64_t(pass_index) * stride;
}
#define model_expansion_arena_for(pass_index) ModelExpansionArenaRef(model_expansion_arena_addr(pass_index)).arena

struct PartHistoryVisibilityHeaderData
{
    uint entity_capacity;
    uint part_row_capacity;
    uint fast_words_offset;
    uint overflow_words_offset;
    uint generation_offset;
    uint total_bytes;
    uint overflow_words_per_entity;
    uint part_epoch_offset;   // 模板注册代际（epoch）区起点（rh5-cull-history）
};

layout(buffer_reference, scalar, buffer_reference_align=16)
readonly buffer PartHistoryVisibilityHeaderRef
{
    PartHistoryVisibilityHeaderData header;
};

layout(buffer_reference, scalar, buffer_reference_align=4)
readonly buffer PartHistoryVisibilityReadWordsRef
{
    uint values[];
};

layout(buffer_reference, scalar, buffer_reference_align=4)
buffer PartHistoryVisibilityWriteWordsRef
{
    uint values[];
};

bool part_history_was_visible(const uint64_t history_addr,
                              const uint history_flags,
                              const uint entity_slot,
                              const uint entity_generation,
                              const uint part_index,
                              const uint part_row,
                              const uint part_epoch)
{
    if (history_addr == 0ul
        || (history_flags & MODEL_EXPANSION_HISTORY_FLAG_VALID) == 0u
        || entity_generation == 0u)
        return false;

    const PartHistoryVisibilityHeaderData header =
        PartHistoryVisibilityHeaderRef(history_addr).header;
    if (entity_slot >= header.entity_capacity)
        return false;

    PartHistoryVisibilityReadWordsRef generations =
        PartHistoryVisibilityReadWordsRef(
            history_addr + uint64_t(header.generation_offset));
    if (generations.values[entity_slot] != entity_generation)
        return false;

    // 模板注册代际锚定（rh5-cull-history）：实体上次写历史所用的模板行代际
    // 与本次请求不一致 ⇒ 历史来自另一个模板（行号复用/重建），保守失配。
    // 严格相等语义：双侧同为 0（legacy 路径）自然放行。
    PartHistoryVisibilityReadWordsRef epochs =
        PartHistoryVisibilityReadWordsRef(
            history_addr + uint64_t(header.part_epoch_offset));
    if (epochs.values[entity_slot] != part_epoch)
        return false;

    uint word_index = 0u;
    uint bit_index = 0u;
    uint words_offset = header.fast_words_offset;
    if (part_index < 64u)
    {
        word_index = entity_slot * 2u + (part_index >> 5u);
        bit_index = part_index & 31u;
    }
    else
    {
        if (part_row >= header.part_row_capacity)
            return false;
        word_index = entity_slot * header.overflow_words_per_entity
                   + (part_row >> 5u);
        bit_index = part_row & 31u;
        words_offset = header.overflow_words_offset;
    }

    PartHistoryVisibilityReadWordsRef words =
        PartHistoryVisibilityReadWordsRef(history_addr + uint64_t(words_offset));
    return (words.values[word_index] & (1u << bit_index)) != 0u;
}

void part_history_mark_visible(const uint64_t history_addr,
                               const uint entity_slot,
                               const uint entity_generation,
                               const uint part_index,
                               const uint part_row,
                               const uint part_epoch)
{
    if (history_addr == 0ul || entity_generation == 0u)
        return;

    const PartHistoryVisibilityHeaderData header =
        PartHistoryVisibilityHeaderRef(history_addr).header;
    if (entity_slot >= header.entity_capacity)
        return;

    PartHistoryVisibilityWriteWordsRef generations =
        PartHistoryVisibilityWriteWordsRef(
            history_addr + uint64_t(header.generation_offset));
    generations.values[entity_slot] = entity_generation;

    // 与 was 侧同源锚定：记录本次可见性写入所用的模板行代际。
    PartHistoryVisibilityWriteWordsRef epochs =
        PartHistoryVisibilityWriteWordsRef(
            history_addr + uint64_t(header.part_epoch_offset));
    epochs.values[entity_slot] = part_epoch;

    uint word_index = 0u;
    uint bit_index = 0u;
    uint words_offset = header.fast_words_offset;
    if (part_index < 64u)
    {
        word_index = entity_slot * 2u + (part_index >> 5u);
        bit_index = part_index & 31u;
    }
    else
    {
        if (part_row >= header.part_row_capacity)
            return;
        word_index = entity_slot * header.overflow_words_per_entity
                   + (part_row >> 5u);
        bit_index = part_row & 31u;
        words_offset = header.overflow_words_offset;
    }

    PartHistoryVisibilityWriteWordsRef words =
        PartHistoryVisibilityWriteWordsRef(history_addr + uint64_t(words_offset));
    atomicOr(words.values[word_index],1u << bit_index);
}

// 实例自定义数据池（CPU 上传的输入行表）与输出行表（cull 写入、绘制读 shade）。
// ⚠ 输出表地址**不再**用宏取 `model_expansion_arena.custom_data_addr`：竞技场地址可能尚未发布（0），
//   宏展开到使用点就是一次未判空的 BDA 读。改由 `main()` 判空后解出并经参数下发。
#define instance_custom_data_pool InstanceCustomDataBufferRef(global_addresses.addr_instance_custom_data).rows

// 实体桶组基址表（T3.1）：下标 = blk * kArenaRowsPerPass + 实体索引（与竞技场扇区同形），
// 值 = **块内相对**的该实体模板素材桶组首桶号。展开侧落桶号 = 基址 + part.bucket_slot
// ⇒ 同一模板跨批 / 跨 pass / 跨帧都能得到正确桶号，同模板多实例共享同一组桶（实例化前提）。
// 对齐后的 arena 头部之后紧跟本表，地址由 arena.bucket_base_addr 给出。
layout(buffer_reference, scalar, buffer_reference_align=4) readonly buffer ModelBucketBaseRef
{
    uint values[];
};
#define model_bucket_bases_for(pass_index) ModelBucketBaseRef(model_expansion_arena_for(pass_index).bucket_base_addr).values
#define MODEL_BUCKET_BASE_INVALID 0xFFFFFFFFu

// 二级「shading_group 组基址表」（阶段 1）：下标 = 组表偏移 + part.shading_group，
// 值 = 该组的**块内相对**首桶号。组表偏移由一级表（`model_bucket_bases[实体]`）给出。
// `group_bucket_base_addr == 0`（旧帧槽 / 未启用）⇒ 退回一级表的单组口径。
layout(buffer_reference, scalar, buffer_reference_align=4) readonly buffer ModelGroupBucketBaseRef
{
    uvec4 values[]; // bucket base, effective material ID, effective texture ID, has material
};

// ── 模板行常量镜像（真源 = inc/hgl/scene/ssbo/ModelTemplateRows.h，改那边必须同步这里）──
#define MODEL_LOD_PROXY_COUNT              3u
#define MODEL_TEMPLATE_FLAG_LOD_ENABLED    0x1u   // kModelTemplateFlagLodEnabled
#define MODEL_TEMPLATE_FLAG_SHADOW_PROXY   0x2u   // kModelTemplateFlagShadowProxy
#define MODEL_PART_FLAG_HAS_MATERIAL       0x4u   // kModelPartFlagHasMaterial

// 可见计数（原子递增）
layout(buffer_reference, scalar, buffer_reference_align=4) buffer DrawCountRef
{
    uint value;
};

// 输出：可见实体索引
layout(buffer_reference, scalar, buffer_reference_align=4) buffer VisibleEntityIndicesRef
{
    uint indices[];
};

// 输出：间接绘制命令（VkDrawMeshTasksIndirectCommandEXT 格式）
// 引擎约定：groupCountX = 组数（元素数/组大小），groupCountY = 实例数，groupCountZ = 1
struct DrawMeshTasksIndirectCommand
{
    uint groupCountX;
    uint groupCountY;
    uint groupCountZ;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer DrawIndirectCommandsRef
{
    DrawMeshTasksIndirectCommand commands[];
};

// T5（实例化）：ICB 的 **u32 视图**（stride 4、与上面 12 B/条的命令布局同址对齐）。
// 用途只有一个：对 `groupCountY`（实例数轴）做 `atomicAdd` —— 成员级原子写不能走
// `DrawIndirectCommandsRef`（那个声明按 16 B 对齐、语义是"整条命令"，原子加会与
// `groupCountX/Z` 的幂等写混在一个语句里，读起来分不清哪一半是原子）。下标式
// `cmd × 3 + 1` 与 12 B/条逐字节一致。
layout(buffer_reference, scalar, buffer_reference_align=4) buffer IndirectCmdU32Ref
{
    uint words[];
};

// 输出（形态 B）：per-batch l2w_index 表。消费点 = 发射体 `ResolveTransformID(iid) →
// LocalToWorldIndexRef(pc_root.addr_l2w_index).values[iid] → l2w.mats[行号]`；
// 行值语义 = **L2W 行号**（本 pass 从实体行 `row[Transform]` 取，见本文件下方 `l2w_out_addr` 的写入点）。
layout(buffer_reference, scalar, buffer_reference_align=4) buffer L2WIndexOutRef
{
    uint values[];
};

// 输出（形态 B）：per-batch mesh 参数行（CPU 端 MeshDrawCommand 8B：{geometry_id,
// first_instance}；消费点 `cmds[gl_DrawID]`，first_instance 进 gl_InstanceIndex 链）。
struct BatchCmdRow
{
    uint geometry_id;
    uint first_instance;
};

layout(buffer_reference, scalar, buffer_reference_align=4) buffer BatchCmdsOutRef
{
    BatchCmdRow cmds[];
};

// 输出（形态 B）：per-batch 材质行表（CPU 端 MaterialInstanceAddresses 24B 六字段；
// 消费点 = MTL_ROW/MTL_TEX 宏 `values[data_index]`）。shadow_owner_lo/hi 由实体
// slot+generation 构成 bit63 命名空间身份（generation=0 ⇒ 0/0 无身份）。
struct MtlRow
{
    uint  payload_index;
    uint  texture_reference_index;
    float shadow_bias_multiplier;
    uint  shadow_flags;
    uint  shadow_owner_lo;
    uint  shadow_owner_hi;
};

layout(buffer_reference, scalar, buffer_reference_align=4) buffer MtlRowsOutRef
{
    MtlRow values[];
};

layout(buffer_reference, scalar, buffer_reference_align=4) buffer BoneOffsetOutRef
{
    uint values[];
};

// ── T3i（③ 多批）输入：批标签 / 分区 / 每批计数 ─────────────────────────
// 三者由 CPU 按帧槽分份（只写当前份）；cull 在 RenderFrameSync ⇒ 读到的恒是本帧产物。
layout(buffer_reference, scalar, buffer_reference_align=4) readonly buffer BatchTagRef
{
    uint tags[];      // [entity_index] = 批号；0xFFFFFFFF = 不属任何接管批（跳过）
};

// 批的 dispatch 拓扑与派发单位（真源 GpuCullContract.h → engine_constants.glsl）。

struct BatchInfoRow
{
    uint row_base;    // 本批切片在共享竞技场里的起始行
    uint capacity;    // 切片容量（= 本批 item 数；绘制侧 maxDrawCount）
    uint topology;    // TOPOLOGY_*（dispatch 档）
    uint group_size;  // 本批组大小（CPU 单源下发；不在 GLSL 硬编码）
    uint dispatch_mode; // BATCH_DISPATCH_*（direct 或 meshlet）
    uint dispatch_flags; // low Meshlet flags; high bits encode MaterialDepthPrepassRole
};

uint batch_depth_prepass_role(const uint dispatch_flags)
{
    return (dispatch_flags & BATCH_DISPATCH_FLAG_DEPTH_PREPASS_ROLE_MASK)
        >> BATCH_DISPATCH_FLAG_DEPTH_PREPASS_ROLE_SHIFT;
}

bool batch_is_depth_prepass_eligible(const uint dispatch_flags)
{
    const uint role = batch_depth_prepass_role(dispatch_flags);
    return role == MATERIAL_DEPTH_PREPASS_ROLE_OPAQUE_DEPTH_ONLY
        || role == MATERIAL_DEPTH_PREPASS_ROLE_ALPHA_TEST_DEPTH;
}

layout(buffer_reference, scalar, buffer_reference_align=4) readonly buffer BatchInfoRef
{
    BatchInfoRow rows[];
};

layout(buffer_reference, scalar, buffer_reference_align=4) buffer BatchCountersRef
{
    uint counters[];  // [b] = 本批幸存数（= 绘制计数）；[batch_count] = overflow 计数
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer MeshletWorkItemCountRef
{
    uint values[4]; // [count, overflow, capacity, reserved]
};

layout(local_size_x = 64) in;

// ── 球 vs 视锥（6 平面，保守不放大）────────────────────────────────────────
// 部件级细剔除与模板合并包围体粗剔除共用；平面口径与 main 里的 AABB 剔除同源。
// Mirrors ToWorldAABBExtents in BoundingVolumeCull.h.
vec3 world_aabb_extents(const mat4 local_to_world, const vec3 local_extents)
{
    return abs(local_to_world[0].xyz) * local_extents.x
         + abs(local_to_world[1].xyz) * local_extents.y
         + abs(local_to_world[2].xyz) * local_extents.z;
}

bool sphere_visible(const vec3 center, const float radius,
                    const uint arena_flags, const uint diagnostic_stage)
{
    if ((arena_flags & MODEL_EXPANSION_FLAG_CULL_BYPASS) != 0u)
        return true;
    if (!cull_diagnostic_stage_active(arena_flags, diagnostic_stage))
        return true;

    const CameraInfoData cam = camera;

    for (int i = 0; i < 6; ++i)
    {
        const vec4 plane = cam.frustum_planes[i];

        if (dot(plane.xyz, center) + plane.w < -radius)
            return false;
    }

    return true;
}

// ── T3.1：单实例落桶（legacy 与模板展开共用；T5 实例化契约的唯一写口）──────
// 布局行（`BatchInfoRow`）描述的是**素材桶**而非"整批"：同材质批内按
// `geometry_id` 聚类，一个桶 = 一种几何 = 一条实例化 draw。
//
//  · `cmd_index = block_base + bucket` —— 命令空间（ICB 与 cmds 表共用，块内
//    绝对桶号）。绘制侧把 cmds 的 push 地址加 `cmd_base × 8`、ICB 起点取
//    `cmd_base × 12` ⇒ `gl_DrawID` 是桶在**本批**内的相对序号。
//  · `inst_row  = binfo.row_base + slot` —— 实例空间（arena 绝对行号，本桶的
//    第 slot 个幸存实例）。l2w/mtl 的 push 偏移恒 0 ⇒ `gl_InstanceIndex` 直接
//    等于本行号，一条命令用 `groupCountY` 承载整桶实例。
//
// `groupCountX/Z` 同值幂等写（同桶所有线程写同一个值，无竞争）；
// `groupCountY`（实例数）**只能原子累加** —— 清零由 CPU 在 cull cmd 内的
// FillBuffer 完成（`GPUCullSystem::Update`），故这里不做初始写。
// `cmds[cmd_index]` 同样同值幂等写（geometry_id + 本桶实例行起点）。
//
// `expansion == false`：l2w_out 写 `transform_id`（legacy 语义，逐字节不变）。
// `expansion == true` ：l2w_out 写**展开段行号**并把 `part_l2w` 写进该行 ——
//   legacy 行号空间只有 32 bit 且指向实体变换，装不下 per-part 矩阵。
// 返回分配的批次实例行；0xFFFFFFFF = 桶未接管 / 溢出。
uint emit_bucket_instance(const uint blk,
                          const uint output_stream,
                          const uint bucket,
                          const uint cur_batch_count,
                          const uint geometry_id,
                          const uint transform_id,
                          const EntityGPUData entity,
                          const uint material_id,
                          const uint texture_id,
                          const bool expansion,
                          const mat4 part_l2w,
                          const mat4 prev_part_l2w,
                          const uint l2w_base_row,
                          const uint l2w_capacity,
                          const uint64_t custom_data_addr,
                          const uint meshlet_count,
                          const uint part_row,
                          const uint meshlet_first,
                          const uint entity_index,
                          const bool has_custom_override,
                          const vec4 custom_override)
{
    const uint input_block_base = blk * pc.batch_block_stride;
    const uint output_block_base = output_stream * pc.batch_block_stride;
    const BatchInfoRow binfo =
        BatchInfoRef(pc.batch_info_addr).rows[input_block_base + bucket];

    if (binfo.capacity == 0u)
        return 0xFFFFFFFFu; // 本 pass 未接管该批（布局行未写）

    BatchCountersRef counters = BatchCountersRef(pc.batch_counter_addr);
    const uint slot = atomicAdd(counters.counters[output_block_base + bucket], 1u);

    // 3A：溢出 = 批归属/部件桶与容量不同源（布局错配/越界）⇒ 跳过 + 计入**本块**
    // 溢出槽；台架把该计数当**硬判据**（非零即红）。
    // `expansion` 追加一条：展开段行也必须够（段容量按实例行计，与 arena 行 1:1）。
    if (slot >= binfo.capacity || (expansion && slot >= l2w_capacity))
    {
        atomicAdd(counters.counters[output_block_base + cur_batch_count], 1u);
        return 0xFFFFFFFFu;
    }

    const uint input_sector_base = blk * pc.max_visible_count;
    if(binfo.row_base<input_sector_base)
    {
        atomicAdd(counters.counters[output_block_base + cur_batch_count],1u);
        return 0xFFFFFFFFu;
    }

    const uint output_sector_base = output_stream * pc.max_visible_count;
    const uint local_row_base = binfo.row_base - input_sector_base;
    const uint cmd_index = output_block_base + bucket;
    const uint inst_row = output_sector_base + local_row_base + slot;

    const MeshDrawParamsHeadData mdph = mesh_draw_params_pool[geometry_id];
    uint element_count = mdph.is_indexed != 0u ? mdph.index_count : mdph.vertex_count;
    if (binfo.topology == TOPOLOGY_LINES)
        element_count >>= 1u;   // 线：元素数 = **段数**（每线程 1 段；CPU 侧组数同式，组大小见 MeshDispatchGroupSize）
    uint group_count_x = (element_count + binfo.group_size - 1u) / binfo.group_size;
    if (binfo.dispatch_mode == BATCH_DISPATCH_MESHLET)
        group_count_x =
            (meshlet_count + MESHLET_TASK_MAX_SURVIVORS - 1u)
            / MESHLET_TASK_MAX_SURVIVORS;

    {
        DrawIndirectCommandsRef icb = DrawIndirectCommandsRef(pc.indirect_commands_addr);
        icb.commands[cmd_index].groupCountX = group_count_x;
        icb.commands[cmd_index].groupCountZ = 1u;

        atomicAdd(IndirectCmdU32Ref(pc.indirect_commands_addr).words[cmd_index * 3u + 1u], 1u);
    }

    BatchCmdsOutRef(pc.cmds_out_addr).cmds[cmd_index] =
        BatchCmdRow(geometry_id, output_sector_base + local_row_base);

    if (blk == 0u
        && binfo.dispatch_mode == BATCH_DISPATCH_MESHLET
        && meshlet_count != 0u)
    {
        uint64_t work_item_address = world_addresses.addr_meshlet_work_items;
        uint64_t work_item_count_address = world_addresses.addr_meshlet_work_item_count;
        uint work_item_row = inst_row;
        if(output_stream==CULL_OUTPUT_STREAM_MAIN_LATE
           &&world_addresses.addr_model_expansion!=0ul)
        {
            const ModelExpansionArenaData late_arena =
               model_expansion_arena_for(blk);
            work_item_address = late_arena.late_meshlet_work_items_addr;
            work_item_count_address = late_arena.late_meshlet_work_item_count_addr;
            work_item_row = inst_row-late_arena.late_instance_sector_offset;
        }

        if(work_item_address!=0ul&&work_item_count_address!=0ul)
        {
            MeshletWorkItemCountRef work_item_counts =
                MeshletWorkItemCountRef(work_item_count_address);
            if(work_item_row>=work_item_counts.values[2])
            {
                atomicAdd(work_item_counts.values[1],1u);
            }
            else
            {
                MeshletWorkItemBufferRef work_items =
                    MeshletWorkItemBufferRef(work_item_address);
                work_items.rows[work_item_row].instance_row = inst_row;
                work_items.rows[work_item_row].part_row = part_row;
                work_items.rows[work_item_row].geometry_id = geometry_id;
                work_items.rows[work_item_row].meshlet_first = meshlet_first;
                work_items.rows[work_item_row].meshlet_count = meshlet_count;
                work_items.rows[work_item_row].material_variant = 0u;
                work_items.rows[work_item_row].meshlet_flags =
                    binfo.dispatch_flags & MESHLET_FLAG_ALLOW_BACKFACE_CONE_CULLING;
                if (entity.bone_palette_offset != 0u)
                    work_items.rows[work_item_row].meshlet_flags &=
                        ~MESHLET_FLAG_ALLOW_BACKFACE_CONE_CULLING;
                work_items.rows[work_item_row].entity_index = entity_index;
                atomicAdd(work_item_counts.values[0],1u);
                const ModelExpansionArenaData lod_arena = model_expansion_arena_for(blk);
                const uint64_t selection_address = output_stream == CULL_OUTPUT_STREAM_MAIN_LATE
                    ? lod_arena.cluster_lod_late_addr : lod_arena.cluster_lod_early_addr;
                const ClusterGeometryBaseData geometry =
                    ClusterGeometryBaseBufferRef(global_addresses.addr_cluster_geometry_base_pool)
                        .rows[geometry_id];
                // 蒙皮实例的绑定姿态误差预算不代表动画变形后的误差：保守跳过 Cluster LOD 选级，
                // 始终使用叶前缀（等效动态误差放大到最细层），待引入动态包围体后再放开粗层。
                if (selection_address != 0ul && geometry.cluster_count > geometry.leaf_count
                    && entity.bone_palette_offset == 0u
                    && (lod_arena.flags & (MODEL_EXPANSION_FLAG_CULL_BYPASS
                        | MODEL_EXPANSION_FLAG_DIAGNOSTIC_RECORDS)) == 0u)
                {
                    ClusterLodScratch selection = ClusterLodScratch(selection_address);
                    if (work_item_row >= selection.words[11])
                    {
                        atomicAdd(selection.words[4], 1u);
                    }
                    else
                    {
                        const uint candidate = atomicAdd(selection.words[0], 1u);
                        if (candidate >= selection.words[11])
                        {
                            atomicMin(selection.words[0], selection.words[11]);
                            atomicAdd(selection.words[4], 1u);
                        }
                        else
                        {
                            selection.words[CLUSTER_LOD_HEADER_WORDS + candidate] = work_item_row;
                            work_items.rows[work_item_row].meshlet_flags |= MESHLET_FLAG_CLUSTER_SELECTION;
                        }
                    }
                }
            }
        }
    }

    if (expansion)
    {
        const uint local_instance_row =
            output_stream==CULL_OUTPUT_STREAM_MAIN_LATE
                ? inst_row-model_expansion_arena_for(blk).late_instance_sector_offset
                : inst_row-output_sector_base;
        const uint l2w_row = l2w_base_row + local_instance_row;

        L2WIndexOutRef(pc.l2w_out_addr).values[inst_row] = l2w_row;
        l2w_world_write.mats[l2w_row] = part_l2w;

        const ModelExpansionArenaData prev_arena = model_expansion_arena_for(blk);
        if (output_stream != CULL_OUTPUT_STREAM_SHADOW
            && prev_arena.prev_l2w_base_row != uint64_t(0))
        {
            const uint prev_l2w_row =
                uint(prev_arena.prev_l2w_base_row)+local_instance_row;
            l2w_world_write.mats[prev_l2w_row] = prev_part_l2w;
        }
    }
    else
        L2WIndexOutRef(pc.l2w_out_addr).values[inst_row] = transform_id;

    // Must match CardShadowProxyContract.h MakeShadowOwnerIdFromEntity:
    // bit63 | (world_domain << 55) | (generation << 32) | entity_index.
    // Invalid / out-of-range generations and an exhausted world domain publish
    // no owner (0) instead of aliasing another entity or world.
    const uint world_domain = (pc.cull_phase_mode >> 8u) & 0xFFu;
    const uint64_t shadow_owner =
        (entity.entity_generation == 0u
         || entity.entity_generation > 0x7FFFFFu
         || world_domain == 0u)
        ? uint64_t(0)
        : (uint64_t(1) << uint64_t(63))
        | (uint64_t(world_domain) << uint64_t(55))
        | (uint64_t(entity.entity_generation) << uint64_t(32))
        | uint64_t(entity_index);
    MtlRowsOutRef(pc.mtl_out_addr).values[inst_row] =
        MtlRow(material_id,
               texture_id,
               entity.shadow_bias_multiplier,
               (entity.shadow_receive == 0u ? 1u : 0u)
                   | ((entity.shadow_receive >> 1u) << 1u),
               uint(shadow_owner & uint64_t(0xFFFFFFFF)),
               uint(shadow_owner >> uint64_t(32)));

    if (pc.bone_offset_out_addr != uint64_t(0))
        BoneOffsetOutRef(pc.bone_offset_out_addr).values[inst_row] = entity.bone_palette_offset;

    // T6.3：逐实例自定义颜色落到本批实例行。
    // ⚠ `custom_data_addr` 必须由调用方在**判空后**解出并传入 —— 本处直接读
    //   `model_expansion_arena.custom_data_addr`（竞技场尚未发布时地址为 0）是 BDA 空指针解引用，
    //   AMD 驱动会立刻 `VK_ERROR_DEVICE_LOST`；且编译器可能把该 load 提到判空之外（与
    //   `stage_common_head.glsl` 的 `ResolveInstanceCustomColor` 同一口径）。
    if (custom_data_addr != uint64_t(0))
    {
        vec4 custom_color = has_custom_override ? custom_override : vec4(1.0, 1.0, 1.0, 1.0);
        if (!has_custom_override && entity.custom_data_index != 0u
            && global_addresses.addr_instance_custom_data != uint64_t(0))
        {
            custom_color = instance_custom_data_pool[entity.custom_data_index].custom_color;
        }
        InstanceCustomDataBufferRef(custom_data_addr).rows[inst_row].custom_color = custom_color;
    }

    return inst_row;
}

// ── T4.1 空壳：LOD / HLOD 代理选择 ──────────────────────────────────────────
// 级命名与阈值口径见 `ModelTemplateRows.h`（级 0 = 本体；级 i+1 ⇐ 槽 i）。
// 屏幕占比 = 实例外接球在 NDC 半高的比例：`r * cot(fovY/2) / dist`。
// `|projection[1][1]| == cot(fovY/2)`（本引擎投影按 RH_ZO 约定，m11 为负 ⇒ 取绝对值）。
//
// 当前启用前提 = `flags & kModelTemplateFlagLodEnabled`（bit 0）。CPU 不给代理 ⇒
// 位恒 0 ⇒ **恒返回本体**，与改造前逐字节一致（零回归面）。
//
// 换级是**逐实体统一**的（不逐部件）：同一实例只落一级，绝不混级。
// 代理模板的部件桶必须由 CPU 并进同一 (批, 模板) 的桶组 —— 否则代理部件会读到
// 别的模板的桶（`bucket_base` 是 per-实体的，组内槽号必须属于被选中的那个模板）。
uint select_lod_template_id(const uint base_template_id,
                            const ModelTemplateRowData base_tpl,
                            const vec3 world_center,
                            const float world_radius,
                            const uint arena_flags)
{
    if ((arena_flags & MODEL_EXPANSION_FLAG_CULL_BYPASS) != 0u)
        return base_template_id;
    if ((base_tpl.flags & uint(MODEL_TEMPLATE_FLAG_LOD_ENABLED)) == 0u)
        return base_template_id;

    const float cot_half_fov = max(abs(camera.projection[1][1]), 1e-4);
    const float dist = max(distance(world_center, camera.pos), 1e-4);
    const float ratio = world_radius * cot_half_fov / dist;

    // 槽序 = 由细到粗（槽 0 最细、阈值最高）；阈值沿槽严格非增（CPU 侧校验）。
    // 从**最粗**槽往回找：命中的最后一槽 = 该占比适用最粗一级 ⇒ 一次命中即最合适级别。
    for (uint i = uint(MODEL_LOD_PROXY_COUNT); i > 0u; --i)
    {
        const uint slot = i - 1u;
        const uint proxy_id = base_tpl.lod_proxy_template_ids[slot];

        if (proxy_id == 0u || base_tpl.lod_screen_ratios[slot] <= 0.0)
            continue;

        if (ratio > base_tpl.lod_screen_ratios[slot])
            continue;

        const ModelTemplateRowData proxy = model_templates[proxy_id];

        if (proxy.part_count == 0u || proxy.part_offset == 0u)
            continue;    // 代理空壳：跳过该级，继续找更细的

        return proxy_id;
    }

    return base_template_id;
}

const uint MODEL_BATCH_MAX_INSTANCES = 65536u;

struct ModelBatchEntityDescData
{
    uint64_t matrix_addr;
    uint matrix_offset;
    uint matrix_count;
    uint64_t custom_addr;
    uint custom_offset;
    uint flags;
};
layout(buffer_reference, scalar, buffer_reference_align=16) buffer ModelBatchEntityDescRef
{
    ModelBatchEntityDescData rows[];
};
layout(buffer_reference, scalar, buffer_reference_align=16) buffer ModelBatchMat4Ref
{
    mat4 rows[];
};
layout(buffer_reference, scalar, buffer_reference_align=16) buffer ModelBatchVec4Ref
{
    vec4 rows[];
};

// ── T3.1：模板实体逐部件展开 ────────────────────────────────────────────────
// 一个实体 = 一个模板实例；模板下的每个部件各自落**一个实例**（不产生新命令 ⇒
// 绘制侧命令数仍由 CPU 决定，唯一变化是 `groupCountY` 变大）。
// 部件 ⇒ 素材桶：CPU 装批时按 (批, 模板) 分配一段连续桶 = **模板素材桶组**，并把
// 组基址写进槽表的 `blk * kArenaRowsPerPass + 实体索引` 行；展开侧
// `桶号 = 组基址 + part.bucket_slot`。同模板多实例共享同一组桶 ⇒ 实例化成立。
void expand_template_entity(const uint blk,
                            const uint output_stream,
                            const uint cur_batch_count,
                            const uint entity_slot,
                            const EntityGPUData entity,
                            const RenderItemDescriptor ids_blk,
                            const mat4 entity_root_l2w,
                            const uint transform_id,
                            const uint64_t group_bucket_addr,
                            const uint arena_flags,
                            const uint entity_evaluated_stage_mask,
                            const uint entity_rejected_stage_mask)
{
    const ModelExpansionArenaData arena = model_expansion_arena_for(blk);
    const bool history_valid =
        (arena.history_flags & MODEL_EXPANSION_HISTORY_FLAG_VALID) != 0u;
    const bool two_phase_early =
        blk == 0u
        && (pc.cull_phase_mode & 0xFFu) == CULL_PHASE_TWO_PHASE_EARLY
        && output_stream == CULL_OUTPUT_STREAM_MAIN_EARLY;
    const bool two_phase_late =
        blk == 0u
        && (pc.cull_phase_mode & 0xFFu) == CULL_PHASE_TWO_PHASE_LATE
        && output_stream == CULL_OUTPUT_STREAM_MAIN_LATE;
    const uint output_l2w_base_row =
        output_stream==CULL_OUTPUT_STREAM_MAIN_LATE
            ? arena.late_l2w_base_row
            : (output_stream==CULL_OUTPUT_STREAM_SHADOW
                ? arena.shadow_l2w_base_row
                : arena.l2w_base_row);

    // 一级表保存的是包含 pass 分区起点的二级组表绝对偏移。
    const uint tag_bucket_base = model_bucket_bases_for(blk)[blk * pc.max_visible_count + entity_slot];

    if (tag_bucket_base == MODEL_BUCKET_BASE_INVALID)
        return;    // 本批没给该实体分配桶组（CPU 未接管 / 模板未打包）⇒ 不画，不猜默认值

    ModelTemplateRowData tpl = model_templates[entity.model_template_id];

    if (tpl.part_count == 0u || tpl.part_offset == 0u)
        return;

    ModelBatchEntityDescData batch_desc = ModelBatchEntityDescData(uint64_t(0), 0u, 0u, uint64_t(0), 0u, 0u);
    if (arena.batch_entity_desc_addr != uint64_t(0))
        batch_desc = ModelBatchEntityDescRef(arena.batch_entity_desc_addr).rows[entity_slot];
    const bool is_batch = (batch_desc.flags & MODEL_BATCH_DESC_FLAG_PRESENT) != 0u;
    if (is_batch && batch_desc.matrix_count == 0u)
        return;
    if (is_batch && batch_desc.matrix_count > MODEL_BATCH_MAX_INSTANCES)
        return;
    const bool batch_external = is_batch && (batch_desc.flags & MODEL_BATCH_DESC_FLAG_EXTERNAL) != 0u;
    const uint instance_count = is_batch ? batch_desc.matrix_count : 1u;
    const uint64_t batch_color_base = arena.batch_matrix_addr
        + uint64_t(arena.batch_matrix_capacity) * uint64_t(64);
    // E2: graphics qualification is independent of classification's diagnostic
    // Valid bit. The extension table address is a fixed ABI distance from the
    // descriptor table (asserted by C++ kModelBatchExtensionTableOffsetFromDesc).
    const uint64_t batch_extension_addr =
        (is_batch && arena.batch_entity_desc_addr != uint64_t(0)
         && (batch_desc.flags & MODEL_BATCH_DESC_FLAG_HAS_EXTENSION) != 0u)
            ? arena.batch_entity_desc_addr
                + uint64_t(MODEL_BATCH_EXTENSION_TABLE_OFFSET_FROM_DESC)
            : uint64_t(0);

    for (uint batch_index = 0u; batch_index < instance_count; ++batch_index)
    {
    mat4 root_l2w = entity_root_l2w;
    if (is_batch)
    {
        if (batch_external)
        {
            if (batch_desc.matrix_addr == uint64_t(0))
                continue;
            root_l2w = ModelBatchMat4Ref(batch_desc.matrix_addr).rows[batch_index];
        }
        else if (arena.batch_matrix_addr != uint64_t(0)
              && batch_desc.matrix_offset + batch_index < arena.batch_matrix_capacity)
            root_l2w = ModelBatchMat4Ref(arena.batch_matrix_addr).rows[batch_desc.matrix_offset + batch_index];
        else
            continue;
    }
    vec4 custom_override = vec4(1.0);
    bool has_custom_override = false;
    if (is_batch)
    {
        if (batch_external)
        {
            if (batch_desc.custom_addr != uint64_t(0))
            {
                custom_override = ModelBatchVec4Ref(batch_desc.custom_addr).rows[batch_index];
                has_custom_override = true;
            }
        }
        else if (arena.batch_matrix_addr != uint64_t(0)
              && batch_desc.custom_offset + batch_index < arena.batch_matrix_capacity)
        {
            custom_override = ModelBatchVec4Ref(batch_color_base).rows[batch_desc.custom_offset + batch_index];
            has_custom_override = true;
        }
    }
    if (batch_extension_addr != uint64_t(0) && batch_index < batch_desc.matrix_count)
    {
        const ModelBatchExtensionDescData extension =
            ModelBatchExtensionRef(batch_extension_addr).rows[entity_slot];
        if ((extension.version_flags & MODEL_BATCH_EXTENSION_VERSION_MASK)
                == MODEL_BATCH_EXTENSION_VERSION
         && (extension.version_flags & MODEL_BATCH_EXTENSION_FLAG_DRAWABLE) != 0u
         && extension.decision_addr != uint64_t(0))
        {
            const uint expected_version = uint(extension.reserved >> 32u);
            const ModelBatchDecisionData decision =
                ModelBatchDecisionRef(extension.decision_addr).rows[batch_index];
            const uint decision_version =
                decision.history_state >> MODEL_BATCH_DECISION_VERSION_SHIFT;
            if (expected_version != 0u && decision_version == expected_version)
            {
                if (decision.state == MODEL_BATCH_DECISION_IMPOSTOR
                 || decision.state == MODEL_BATCH_DECISION_HIDDEN)
                    continue;
                if (decision.state == MODEL_BATCH_DECISION_CROSSFADE)
                {
                    // Complementary model coverage: preserve unrelated custom
                    // RGB and existing alpha, applying only the model alpha.
                    const float model_alpha = clamp(float(decision.weight_q9 & 0x1FFu) / 511.0,
                                                    0.0, 1.0);
                    custom_override.a *= model_alpha;
                    has_custom_override = true;
                }
            }
        }
    }
    const uint prev_transform_id = (entity.prev_transform_id != 0u)
                                       ? entity.prev_transform_id
                                       : transform_id;
    const mat4 prev_root_l2w = is_batch ? root_l2w : l2w_world.mats[prev_transform_id];

    // ── 粗包围球（世界空间）：LOD 选级 / 粗剔除共用 ──────────────────────
    // `local_bound_center_radius.w < 0` = 模板未填包围体 ⇒ 不做距离判断。
    const bool has_bound = tpl.local_bound_center_radius.w >= 0.0;
    // 蒙皮实例：动画姿态可能超出静态 bind 包围体，剔除半径保守放大。
    const float skin_bound_scale = (entity.bone_palette_offset != 0u) ? 2.0 : 1.0;

    vec3 bound_center = vec3(0.0);
    float bound_radius = 0.0;

    if (has_bound)
    {
        bound_center = (root_l2w * vec4(tpl.local_bound_center_radius.xyz, 1.0)).xyz;

        const float bound_scale = max(length(root_l2w[0].xyz),
                                      max(length(root_l2w[1].xyz), length(root_l2w[2].xyz)));

        bound_radius = tpl.local_bound_center_radius.w * bound_scale * skin_bound_scale;
    }

    // ── T4.1 空壳：LOD 代理 ────────────────────────────────────────────────
    // 只在**直接渲染** pass（块 0）换级；阴影 pass 走自己的代理（见下）。
    if (blk == 0u && has_bound)
    {
        const uint lod_id = select_lod_template_id(
            entity.model_template_id, tpl, bound_center, bound_radius, arena_flags);

        if (lod_id != entity.model_template_id)
            tpl = model_templates[lod_id];
    }

    // ── T4.2 空壳：阴影代理 ────────────────────────────────────────────────
    // 阴影 pass（块 1）若模板登记了阴影代理模板，则整棵子树换成代理的部件
    //（典型用法：楼房 ⇒ 一个 Cube）。当前版本 `shadow_proxy_template_id` 恒 0 ⇒
    // 直通；启用时代理模板的部件桶也必须被 CPU 并入同一批的桶组。
    if (blk != 0u && (tpl.flags & MODEL_TEMPLATE_FLAG_SHADOW_PROXY) != 0u &&
        tpl.shadow_proxy_template_id != 0u)
    {
        const ModelTemplateRowData proxy = model_templates[tpl.shadow_proxy_template_id];

        if (proxy.part_count != 0u && proxy.part_offset != 0u)
            tpl = proxy;
    }

    // 粗剔除：用**当前生效**模板的包围体（换级后是代理的包围体；代理未填则退回本体）
    if (blk == 0u && has_bound)
    {
        const float cull_scale = max(length(root_l2w[0].xyz),
                                     max(length(root_l2w[1].xyz), length(root_l2w[2].xyz)));

        vec3 cull_center = bound_center;
        float cull_radius = bound_radius;

        if (tpl.local_bound_center_radius.w >= 0.0)
        {
            cull_center = (root_l2w * vec4(tpl.local_bound_center_radius.xyz, 1.0)).xyz;
            cull_radius = tpl.local_bound_center_radius.w * cull_scale * skin_bound_scale;
        }

        // 取两者较大者：代理包围体可能小于本体，粗剔除不能因此漏删/误删
        if (!sphere_visible(cull_center, max(cull_radius, bound_radius),
                            arena_flags, CULL_DIAGNOSTIC_STAGE_S3_ENTITY_FRUSTUM))
        {
            if (blk == 0u)
            {
                const uint stage_bit =
                    1u << CULL_DIAGNOSTIC_STAGE_S3_ENTITY_FRUSTUM;
                record_cull_diagnostic(
                    arena_flags,
                    make_cull_diagnostic_record(
                        entity_slot,
                        entity.entity_generation,
                        entity.model_template_id,
                        0xFFFFFFFFu,
                        0u,
                        entity_evaluated_stage_mask | stage_bit,
                        entity_rejected_stage_mask | stage_bit,
                        0xFFFFFFFFu,
                        empty_cull_diagnostic_hzb_data()));
            }
            return;
        }
    }

    for (uint p = 0u; p < tpl.part_count; ++p)
    {
        // 部件可见位（`GPUModelRefComponent::part_visibility_mask` 的 GPU 侧镜像）。
        // ⚠ `p >= 64` 时移位是**未定义行为**（GLSL 与 C++ 同规）⇒ 先判 `p < 64`：
        //   超出掩码覆盖范围的部件默认保持可见（不得被 UB 随机剔除）。
        if (p < 64u && ((entity.model_part_mask >> uint64_t(p)) & uint64_t(1)) == uint64_t(0))
            continue;

        const uint part_row = tpl.part_offset + p;
        const ModelPartRowData part = model_parts[part_row];
        const bool was_visible =
            (!is_batch && (two_phase_early || two_phase_late))
                ? part_history_was_visible(arena.part_history_read_addr,
                                           arena.history_flags,
                                           entity_slot,
                                           entity.entity_generation,
                                           p,
                                          part_row,
                                          tpl.template_generation)
                : false;

        if (part.geometry_id == 0u)
            continue;    // 空部件（行 0 哨兵惯例）

        // 阴影 pass：只投可投影部件（`kModelPartFlagCanCastShadow`）
        if (blk != 0u && (part.part_flags & 1u) == 0u)
            continue;

        // 模板内无几何的部件（CPU 侧已标无槽）：`bucket_slot` 为哨兵
        if (part.bucket_slot == 0xFFFFFFFFu)
            continue;

        // 部件 → 素材桶：先经二级组表取所属 shading_group 的组基址；
        // 组表未启用（旧槽）或该组在本 pass 不参与 ⇒ 前者回退一级表、后者跳过该部件。
        uint part_bucket_base = tag_bucket_base;
        uvec4 group_route = uvec4(MODEL_BUCKET_BASE_INVALID, 0u, 0u, 0u);

        if (group_bucket_addr != uint64_t(0))
        {
            group_route =
                ModelGroupBucketBaseRef(group_bucket_addr).values[tag_bucket_base + part.shading_group];
            part_bucket_base = group_route.x;

            if (part_bucket_base == MODEL_BUCKET_BASE_INVALID)
                continue;    // 该组本 pass 不绘制（如透明件不投阴影）——只丢部件，不丢整个实例
        }

        const uint bucket = part_bucket_base + part.bucket_slot;
        const uint part_dispatch_flags =
            BatchInfoRef(pc.batch_info_addr).rows[blk * pc.batch_block_stride + bucket]
                .dispatch_flags;
        const bool depth_eligible =
            batch_is_depth_prepass_eligible(part_dispatch_flags);

        const mat4 part_l2w = root_l2w * part.local_matrix;
        const mat4 prev_part_l2w = prev_root_l2w * part.local_matrix;

        uint evaluated_stage_mask = entity_evaluated_stage_mask;
        uint rejected_stage_mask = entity_rejected_stage_mask;
        CullDiagnosticHZBData hzb_diagnostic_data =
            empty_cull_diagnostic_hzb_data();

        // 部件级细剔除（仅主帧 pass）：球测。`w < 0` = 始终可见哨兵
        if (blk == 0u && part.aabb_center_radius.w >= 0.0)
        {
            vec3 part_center =
                (part_l2w * vec4(part.aabb_center_radius.xyz, 1.0)).xyz;
            const float part_radius = part.aabb_center_radius.w * skin_bound_scale;
            const float part_scale = max(length(part_l2w[0].xyz),
                                         max(length(part_l2w[1].xyz), length(part_l2w[2].xyz)));
            if ((arena_flags & MODEL_EXPANSION_FLAG_FAULT_WRONG_WORLD_TRANSFORM) != 0u)
                part_center += vec3(part_radius * part_scale * 0.5, 0.0, 0.0);

            const uint part_frustum_stage =
                CULL_DIAGNOSTIC_STAGE_S4_PART_FRUSTUM;
            if ((arena_flags & MODEL_EXPANSION_FLAG_CULL_BYPASS) == 0u
                && cull_diagnostic_stage_active(arena_flags, part_frustum_stage))
            {
                evaluated_stage_mask |= 1u << part_frustum_stage;
                if (!sphere_visible(part_center,
                                    part_radius * part_scale,
                                    arena_flags,
                                    part_frustum_stage))
                {
                    rejected_stage_mask |= 1u << part_frustum_stage;
                    if (blk == 0u)
                    {
                        record_cull_diagnostic(
                            arena_flags,
                            make_cull_diagnostic_record(
                                entity_slot,
                                entity.entity_generation,
                                entity.model_template_id,
                                part_row,
                                part.geometry_id,
                                evaluated_stage_mask,
                                rejected_stage_mask,
                                0xFFFFFFFFu,
                                empty_cull_diagnostic_hzb_data()));
                    }
                    continue;
                }
            }

            const bool diagnostic_hzb_enabled =
                !two_phase_early
                && cull_diagnostic_stage_active(
                    arena_flags, CULL_DIAGNOSTIC_STAGE_S5_PART_HIZ);
            if ((arena_flags & MODEL_EXPANSION_FLAG_CULL_BYPASS) == 0u
                && (two_phase_late || diagnostic_hzb_enabled)
                && world_addresses.addr_hzb_depth != 0ul
                && world_addresses.hzb_mip_count != 0u
                )
            {
                evaluated_stage_mask |=
                    1u << CULL_DIAGNOSTIC_STAGE_S5_PART_HIZ;
                HZBSphereTestDetails hzb_test_details;
                const bool part_visible = HZBTestSphereDetailed(
                    world_addresses.addr_hzb_depth,
                    world_addresses.hzb_width,
                    world_addresses.hzb_height,
                    world_addresses.hzb_mip_count,
                    camera.vp,
                    part_center,
                    ((arena_flags & MODEL_EXPANSION_FLAG_FAULT_SHRINK_BOUNDS) != 0u)
                        ? part_radius * part_scale * 0.5
                        : part_radius * part_scale,
                    vec2(world_addresses.hzb_width,
                         world_addresses.hzb_height),
                    camera.use_reversed_z != 0u,
                    (arena_flags & MODEL_EXPANSION_FLAG_FAULT_WRONG_Z_COMPARISON) != 0u,
                    (arena_flags & MODEL_EXPANSION_FLAG_FAULT_FORCE_HZB_MISS) != 0u,
                    (arena_flags & MODEL_EXPANSION_FLAG_FAULT_FORCE_MIP0) != 0u,
                    hzb_test_details);
                hzb_diagnostic_data = CullDiagnosticHZBData(
                    hzb_test_details.mip,
                    hzb_test_details.screen_texel_bounds,
                    hzb_test_details.nearest_depth,
                    hzb_test_details.extreme_depth,
                    hzb_test_details.sampled);
                if (!part_visible)
                {
                    rejected_stage_mask |=
                        1u << CULL_DIAGNOSTIC_STAGE_S5_PART_HIZ;
                    if (blk == 0u)
                    {
                        record_cull_diagnostic(
                            arena_flags,
                            make_cull_diagnostic_record(
                                entity_slot,
                                entity.entity_generation,
                                entity.model_template_id,
                                part_row,
                                part.geometry_id,
                                evaluated_stage_mask,
                                rejected_stage_mask,
                                0xFFFFFFFFu,
                                hzb_diagnostic_data));
                    }
                    continue;
                }
            }
        }

        if (two_phase_early
            && (is_batch || !history_valid || !was_visible || !depth_eligible))
            continue;

        if (two_phase_late && depth_eligible)
        {
            if (!is_batch)
                part_history_mark_visible(arena.part_history_write_addr,
                                      entity_slot,
                                      entity.entity_generation,
                                      p,
                                      part_row,
                                      tpl.template_generation);
            if (was_visible)
                continue;
        }

        if (blk == 0u)
        {
            record_cull_diagnostic(
                arena_flags,
                make_cull_diagnostic_record(
                    entity_slot,
                    entity.entity_generation,
                    entity.model_template_id,
                    part_row,
                    part.geometry_id,
                    evaluated_stage_mask,
                    rejected_stage_mask,
                    0xFFFFFFFFu,
                    hzb_diagnostic_data));
        }

        const bool has_part_mtl = (part.part_flags & MODEL_PART_FLAG_HAS_MATERIAL) != 0u;
        const uint material_id = group_route.w != 0u ? group_route.y : (has_part_mtl ? part.material_id : ids_blk.material_id);
        const uint texture_id  = group_route.w != 0u ? group_route.z : (has_part_mtl ? part.texture_id : ids_blk.texture_id);

        emit_bucket_instance(blk,
                             output_stream,
                             bucket,
                             cur_batch_count,
                             part.geometry_id,
                             transform_id,
                             entity,
                             material_id,
                             texture_id,
                             true,
                             part_l2w,
                             prev_part_l2w,
                             output_l2w_base_row,
                             arena.l2w_row_capacity,
                             arena.custom_data_addr,
                             part.meshlet_count,
                             part_row,
                             part.meshlet_offset,
                             entity_slot,
                             has_custom_override,
                             custom_override);
    }
    }
}

void main()
{
    uint entity_index = gl_GlobalInvocationID.x;
    if (entity_index >= pc.entity_count)
        return;

    // 读取实体行
    EntityGPUData entity = entity_gpu_rows[entity_index];

    // 跳过非活跃实体
    if ((entity.flags & 1u) == 0u)  // Active 位
        return;

    // 跳过不可见实体
    if ((entity.flags & 2u) == 0u)  // Visible 位
        return;

    // 读取实体 4-ID 行（T3d-3a：**池口径**的唯一来源）
    //
    // ⚠ 为什么不能像早期版本那样用 `entity.row[2]` 当 geometry_id：那是 `Entity::
    // component_rows[Geometry]` = **组件池行号**（每实体一行），而 AABB 池与
    // MeshDrawParams 池按 **asset geometry_id** 索引（一号双表，每 asset 一行）⇒
    // 两者不同口径（PBRSpheres 实测：组件行 1..100 vs 池 id 1..10）。拿组件行去查池
    // = 越界/错借别人的 AABB ⇒ 剔除判据从根上就是错的（旧版 GPU 与 CPU 参考**错得
    // 同源**，所以 mismatch 仍为 0 —— 假绿，见设计稿 §8.2d）。
    //
    // 本表由 collect 在"本项进批"的同一判据点写入（世界唯一的 4-ID 发布点）
    // ⇒ 与消费侧 cmds/material rows 天然同口径。`geometry_id == 0` = 未上行
    // （行 0 哨兵惯例，含"实体无几何"与"行还没到"两种，都该跳过本帧）。
    const RenderItemDescriptor render_ids = entity_render_ids[entity_index];

    const uint geometry_id = render_ids.geometry_id;   // MeshDrawParams / GeometryAABB 池行

    // L2W 行号仍取实体行表的 `row[Transform]`（B1：变换侧写的**帧槽含基址**行号，
    // 那边已闭环；本表的 transform_id 是原始句柄、含帧槽换算未做 ⇒ 不用它索引 L2W）
    const uint transform_id = entity.row[1u];

    if (transform_id == 0u)
        return;

    // 读取相机信息
    CameraInfoData cam = camera;

    // 读取 L2W 矩阵
    mat4 l2w_matrix = l2w_world.mats[transform_id];

    // ── T3.1：GPU 模型展开总开关 ─────────────────────────────────────────────
    // 三个条件全真才展开：实体是模板实例、竞技场地址已发布、竞技场 flags 位 0 置位。
    // 任一不满足 ⇒ 走 legacy 单实例路径（与改造前逐字节一致）。
    // 地址为 0 时必须**先判空再解引用**（BDA 0 = 空指针）。
    const uint pass_index = (pc.active_output_stream == CULL_OUTPUT_STREAM_SHADOW) ? 1u : 0u;
    const uint64_t expansion_addr = model_expansion_arena_addr(pass_index);
    // ⚠ 竞技场地址未发布（0）时**不得**解引用 `model_expansion_arena`：BDA 空指针读在 AMD
    //   驱动上是立即 `VK_ERROR_DEVICE_LOST`，且编译器会把这类 load 提到 `&&` 判空之前。
    //   ⇒ 只在判空之后一次性解出本帧要用的字段，之后全部走这两个局部量。
    uint arena_flags = 0u;
    uint64_t custom_data_addr = uint64_t(0);
    uint64_t group_bucket_base_addr = uint64_t(0);
    uint64_t part_history_read_addr = uint64_t(0);
    uint64_t part_history_write_addr = uint64_t(0);
    uint part_history_flags = 0u;
    if (expansion_addr != uint64_t(0))
    {
        const ModelExpansionArenaData main_arena = model_expansion_arena_for(pass_index);
        arena_flags = main_arena.flags;
        custom_data_addr = main_arena.custom_data_addr;
        group_bucket_base_addr = main_arena.group_bucket_base_addr;
        part_history_read_addr = main_arena.part_history_read_addr;
        part_history_write_addr = main_arena.part_history_write_addr;
        part_history_flags = main_arena.history_flags;
    }
    const bool expansion_on = (entity.model_template_id != 0u)
                           && ((arena_flags & MODEL_EXPANSION_FLAG_ENABLED) != 0u);

    // ── 外层 6 平面视锥测试：模板实体用**模板包围体**，传统实体用几何 AABB ──────
    //
    // 为什么模板实体不能再用 `render_ids.geometry_id` 的 AABB：模板实体是"整模型载体"，
    // 它的 geometry_id 要么为 0（纯模板实体，无 GeometryData），要么指向一个**从不绘制**
    // 的代表图元（旧补丁）。拿代表图元的盒子判可见性 ⇒ 实例还没出视锥就被剔掉，
    // `expand_template_entity` 根本没机会执行（小盒子剔大模型）。模板行自带
    // `local_bound_*`（本体 ∪ 全部 LOD 代理的并集）才是唯一正确口径。
    //
    // `w < 0` 仍是「始终可见」哨兵（缺包围体 ⇒ 不得静默剔空物体）。

    vec3 world_center  = vec3(0.0);
    vec3 world_extents = vec3(0.0);
    bool bound_test    = false;   // 是否有可用的包围体（false = 始终可见）

    if (expansion_on)
    {
        const ModelTemplateRowData base_tpl = model_templates[entity.model_template_id];

        if (base_tpl.part_count == 0u || base_tpl.part_offset == 0u)
            return;    // 空壳模板：无部件可展开

        if (base_tpl.local_bound_center_radius.w >= 0.0)
        {
            world_center  = (l2w_matrix * vec4(base_tpl.local_bound_center_radius.xyz, 1.0)).xyz;
            world_extents = world_aabb_extents(l2w_matrix, base_tpl.local_bound_extents.xyz);
            bound_test    = true;
        }
    }
    else
    {
        if (geometry_id == 0u)
            return;    // 传统路径：无几何行 = 未上行（行 0 哨兵惯例）

        // 读取几何 AABB（center 和 extents 连续存储）
        vec4 aabb_center  = geometry_aabbs.center_extents[geometry_id * 2u];
        vec4 aabb_extents = geometry_aabbs.center_extents[geometry_id * 2u + 1u];

        // 变换 AABB 中心到世界空间
        world_center  = (l2w_matrix * vec4(aabb_center.xyz, 1.0)).xyz;
        world_extents = world_aabb_extents(l2w_matrix, aabb_extents.xyz);
        bound_test    = (aabb_center.w >= 0.0);
    }

    // 蒙皮实例：动画姿态可能超出静态 bind 包围体，剔除范围保守放大。
    if (bound_test && entity.bone_palette_offset != 0u)
        world_extents *= 2.0;

    // 视锥剔除（6 个平面）。
    // ⚠ center.w = 外接球半径；**< 0 ⇒ 「始终可见」哨兵**（写者：`Geometry::RefreshGeometryAABBRow`
    //   无有效本地 AABB 时填 `GlobalSSBOBufferRegistry::kAlwaysVisibleRadius`=-1，
    //   语义 = 缺数据不得静默剔空物体——2D 几何（V2F 位置）全在这里被救回）。
    //   半径只被哨兵判定消费：extents 才是投影半径的来源（与 CPU 参考逐字同式）。
    //   模板实体同式：`local_bound_center_radius.w < 0` ⇒ 不做外层剔除。
    bool visible = true;
    uint entity_evaluated_stage_mask = 0u;
    uint entity_rejected_stage_mask = 0u;
    const uint entity_frustum_stage =
        CULL_DIAGNOSTIC_STAGE_S3_ENTITY_FRUSTUM;
    const bool entity_frustum_stage_active =
        bound_test
        && (arena_flags & MODEL_EXPANSION_FLAG_CULL_BYPASS) == 0u
        && cull_diagnostic_stage_active(arena_flags, entity_frustum_stage);
    if (entity_frustum_stage_active)
        entity_evaluated_stage_mask |= 1u << entity_frustum_stage;

    for (int i = 0;
         entity_frustum_stage_active
             && (i < 6);
         ++i)
    {
        vec4 plane = cam.frustum_planes[i];
        vec3 normal = plane.xyz;
        float distance = plane.w;

        // 计算 AABB 在平面法线上的投影半径
        float radius = abs(normal.x) * world_extents.x
                     + abs(normal.y) * world_extents.y
                     + abs(normal.z) * world_extents.z;

        // 计算中心到平面的有符号距离
        float center_distance = dot(normal, world_center) + distance;

        // 如果中心距离 < -半径，则完全在平面外侧
        if (center_distance < -radius)
        {
            visible = false;
            entity_rejected_stage_mask |= 1u << entity_frustum_stage;
            break;
        }
    }

    if (!expansion_on || !visible)
    {
        record_cull_diagnostic(
            arena_flags,
            make_cull_diagnostic_record(
                entity_index,
                entity.entity_generation,
                entity.model_template_id,
                0xFFFFFFFFu,
                geometry_id,
                entity_evaluated_stage_mask,
                entity_rejected_stage_mask,
                0xFFFFFFFFu,
                empty_cull_diagnostic_hzb_data()));
    }

    // ── 块 0（主帧 pass）的可见表：口径与单块时代**逐字一致**（不以标签为条件）──
    // T4c2 起块 1（阴影 pass）也要写行，而它不看可见性 ⇒ 不能用早退收工，改用它做块 0 的开关。
    bool cull_ok = visible;
    const uint main_cull_phase_mode = pc.cull_phase_mode & 0xFFu;
    const bool two_phase_main_early =
        main_cull_phase_mode == CULL_PHASE_TWO_PHASE_EARLY
        && pc.active_output_stream == CULL_OUTPUT_STREAM_MAIN_EARLY;
    const bool two_phase_main_late =
        main_cull_phase_mode == CULL_PHASE_TWO_PHASE_LATE
        && pc.active_output_stream == CULL_OUTPUT_STREAM_MAIN_LATE;
    if (visible)
    {
        // 原子递增可见计数
        DrawCountRef draw_count = DrawCountRef(pc.draw_count_addr);
        const uint visible_index = atomicAdd(draw_count.value, 1u);

        // 检查是否超出最大可见数（超出：与单块时代同义——不进可见表、块 0 也不写行）
        if (visible_index >= pc.max_visible_count)
            cull_ok = false;
        else
        {
            // 写入可见实体索引（两档共用）
            VisibleEntityIndicesRef visible_indices = VisibleEntityIndicesRef(pc.visible_indices_addr);
            visible_indices.indices[visible_index] = entity_index;
        }
    }

    // ── T3i（③ 多批）：批标签 → 本批切片 → 写四表 ──────────────────────────
    // 标签 = CPU 批装配直写（当前帧槽；cull 在 RenderFrameSync ⇒ 本帧产物）。
    // 无效/越界 = 不属任何接管批 ⇒ **不写行**（该实体由 CPU 路径绘制），
    // 但仍计入全局幸存（对拍口径不变）。
    // T4c2 同族：标签表**按 pass 分块**（块步长 = 可见表上限，与实体 4-ID 表同口径）——
    // 两个 pass **各查自己那一块**：此前不带 pass 项 ⇒ 两 pass 共用标签，静止物体被按
    // 另一 pass 的批索引写行 ⇒ 挤进批 0（capacity=1）⇒ 切片溢出（计划 §11.9）。
    //
    // 阶段 1：模板实体的接管判据换成**组表是否分配**（`model_bucket_bases != 哨兵`）。
    // 理由：一个实体可以按 shading_group 分流到多个 MaterialBatch，单个 `batch_tag`
    // 表达不了"两组各属不同批"；且纯模板实体没有代表几何体，压根没有桶号可打标签。
    uint tpl_group_off0 = MODEL_BUCKET_BASE_INVALID;
    uint tpl_group_off1 = MODEL_BUCKET_BASE_INVALID;
    uint batch0 = 0xFFFFFFFFu;
    uint batch1 = 0xFFFFFFFFu;
    bool taken0 = false;
    bool taken1 = false;

    // 每个 dispatch 只写自己声明的输出流，因此只查询当前 pass 的路由/标签。
    // 另一 pass 的竞技场头在对应 pass 的 WriteModelExpansionArena 之前 bucket_base_addr
    // 为 0，这里若同时读取会解引用空 BDA（AMD 上直接 VK_ERROR_DEVICE_LOST）。
    if (expansion_on)
    {
        if (pc.active_output_stream == CULL_OUTPUT_STREAM_SHADOW)
        {
            tpl_group_off1 = model_bucket_bases_for(1u)[1u * pc.max_visible_count + entity_index];
            taken1 = (tpl_group_off1 != MODEL_BUCKET_BASE_INVALID);
        }
        else
        {
            tpl_group_off0 = model_bucket_bases_for(0u)[0u * pc.max_visible_count + entity_index];
            taken0 = (tpl_group_off0 != MODEL_BUCKET_BASE_INVALID);
        }
    }
    else
    {
        if (pc.active_output_stream == CULL_OUTPUT_STREAM_SHADOW)
        {
            batch1 = BatchTagRef(pc.batch_tag_addr).tags[1u * pc.max_visible_count + entity_index];
            taken1 = (batch1 != 0xFFFFFFFFu && batch1 < pc.batch_count_shadow);
        }
        else
        {
            batch0 = BatchTagRef(pc.batch_tag_addr).tags[0u * pc.max_visible_count + entity_index];
            taken0 = (batch0 != 0xFFFFFFFFu && batch0 < pc.batch_count);
        }
    }

    if (!taken0 && !taken1)
        return;      // 两个 pass 都不属任何接管批 ⇒ 不写行（该实体由 CPU 路径绘制）

    // ── T4c2：按 pass 两遍写行 ────────────────────────────────────────────
    //  块 0 = 主帧 pass：仍受视锥剔除（`cull_ok`）⇒ 写"幸存者"行；
    //  块 1 = 阴影 pass：**直通档**（不判可见性）⇒ 该批全部项写行。阴影图只看深度、
    //  绘制序无关，故不必搬"批内序号"上 GPU（省一层数据）。
    //  某 pass 未接管该批 ⇒ 该块 `capacity == 0` ⇒ 跳过（块由 CPU 每帧清零）。
    // ── T4c2：按当前活动流写行 ───────────────────────────────────────────
    //  块 0 = 主帧 pass：受视锥剔除（`cull_ok`）⇒ 写"幸存者"行；
    //  块 1 = 阴影 pass：直通档（不判可见性）⇒ 该批全部项写行。
    //  每个 dispatch 严格只写其声明的 pc.active_output_stream。
    const uint blk = (pc.active_output_stream == CULL_OUTPUT_STREAM_SHADOW ? 1u : 0u);
    if (blk == 0u && !cull_ok)
        return;

    const uint output_stream = pc.active_output_stream;
    const uint cur_batch_count = (blk == 0u) ? pc.batch_count : pc.batch_count_shadow;
    const uint batch = (blk == 0u) ? batch0 : batch1;

    // ── T3.1 分流：模板实体 ⇒ 逐部件展开；否则走 legacy 单实例 ──────────────
    // 4-ID 行必须读**本 pass 自己那一半**（材质/纹理二 ID 由 collect 按 pass 写）。
    const RenderItemDescriptor ids_blk =
        entity_render_ids[blk * pc.max_visible_count + entity_index];

    if (expansion_on)
    {
        // 本 pass 未分配组表 ⇒ 该 pass 不画（如纯主帧模型不投阴影）
        if ((blk == 0u ? tpl_group_off0 : tpl_group_off1) == MODEL_BUCKET_BASE_INVALID)
            return;

        expand_template_entity(blk, output_stream, cur_batch_count, entity_index, entity, ids_blk,
                               l2w_matrix, transform_id, group_bucket_base_addr,
                               arena_flags,
                               entity_evaluated_stage_mask,
                               entity_rejected_stage_mask);
        return;
    }

    if (batch == 0xFFFFFFFFu || batch >= cur_batch_count)
        return;

    if (blk == 0u && !expansion_on
        && (two_phase_main_early || two_phase_main_late))
    {
        const uint simple_dispatch_flags =
            BatchInfoRef(pc.batch_info_addr)
                .rows[blk * pc.batch_block_stride + batch]
                .dispatch_flags;
        const bool depth_eligible =
            batch_is_depth_prepass_eligible(simple_dispatch_flags);
        const bool was_visible =
            depth_eligible
                ? part_history_was_visible(part_history_read_addr,
                                           part_history_flags,
                                           entity_index,
                                           entity.entity_generation,
                                           0u,
                                          0u,
                                          0u)   // legacy 路径无模板代际上下文：0==0 放行
                : false;

        if (two_phase_main_early)
        {
            if (!depth_eligible
                || (part_history_flags & MODEL_EXPANSION_HISTORY_FLAG_VALID) == 0u
                || !was_visible)
                return;
        }
        else
        {
            bool part_visible = true;
            if ((arena_flags & MODEL_EXPANSION_FLAG_CULL_BYPASS) == 0u
                && bound_test
                && world_addresses.addr_hzb_depth != 0ul
                && world_addresses.hzb_mip_count != 0u)
            {
                HZBSphereTestDetails hzb_details;
                part_visible = HZBTestSphereDetailed(
                    world_addresses.addr_hzb_depth,
                    world_addresses.hzb_width,
                    world_addresses.hzb_height,
                    world_addresses.hzb_mip_count,
                    cam.vp,
                    world_center,
                    length(world_extents),
                    vec2(world_addresses.hzb_width,
                         world_addresses.hzb_height),
                    cam.use_reversed_z != 0u,
                    (arena_flags & MODEL_EXPANSION_FLAG_FAULT_WRONG_Z_COMPARISON) != 0u,
                    (arena_flags & MODEL_EXPANSION_FLAG_FAULT_FORCE_HZB_MISS) != 0u,
                    (arena_flags & MODEL_EXPANSION_FLAG_FAULT_FORCE_MIP0) != 0u,
                    hzb_details);
            }

            if (!part_visible)
                return;

            if (depth_eligible)
            {
                part_history_mark_visible(part_history_write_addr,
                                          entity_index,
                                          entity.entity_generation,
                                          0u,
                                          0u,
                                          0u);   // legacy 路径：epoch 恒 0
                if (was_visible)
                    return;
            }
        }
    }

    emit_bucket_instance(blk, output_stream, batch, cur_batch_count, geometry_id, transform_id,
                         entity, ids_blk.material_id, ids_blk.texture_id,
                         false, mat4(1.0), mat4(1.0), 0u, 0u, custom_data_addr,
                         0u, 0u, 0u, entity_index, false, vec4(1.0));
}
