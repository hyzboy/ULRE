// @ulre begin
// @ulre name entity_gpu
// @ulre kind Utility
// @ulre priority 0
// @ulre uses descriptor_macros
// @ulre uses scene_ubo
// @ulre end
// entity_gpu.glsl — EntityGPU 实体行的 GLSL 镜像（GPU 剔除的枚举源，T3d-1）
//
// C++ 真源 = inc/hgl/ecs/core/entity/EntityGPU.h（128 B 定长行：flags + type[16] + row[16]
// + work_flags + 事实字段 + 填充，alignas(64)）。两端逐字段同序同型由门用例
// E.entity-gpu-struct-parity 对拍兜底 —— 改任何一端必须同步另一端。
//
// 寻址（§7.2 / P-2）：表基址走世界地址表 world_addresses.addr_entity_gpu（pc_root
// 已指向本帧槽 ⇒ 拿到的恒是**本帧**那份表），行 = 基址 + EntityID.index × 128，
// 直索引、无 CPU 紧凑表。用法：entity_gpu_rows[index].flags / .type[CT] / .row[CT]。
//
// _pad 是**布局契约**不是装饰：scalar layout 下 GLSL 结构按成员紧凑排布，载荷
// 若不以 _pad 填回 128，数组步长就是载荷长而非 C++ 端 alignas(64) 的 128 ⇒
// 第 2 行起全部错位。T3h 起填充区前部划出 shadow 两个事实字段（@88/@92），
// T3.1 起再划出模型模板两个事实字段（@96 template_id / @104 part_mask，
// 8B 对齐 ⇒ @100 显式填充一个 uint），填充剩 16 B。填充在行尾，划用同样不
// 破坏契约，与 offsetof 断言族互验。
//
// 容量（P-B8-6 口径，单源 = C++ 端 ULRE_MAX_VISIBLE_ENTITIES）不进本结构：那是表级常量（本文件是行形状，
// 不是表边界）。
#ifndef HGL_ENTITY_GPU_GLSL
#define HGL_ENTITY_GPU_GLSL

#include "contract/descriptor_macros.glsl"
#include "contract/engine_constants.glsl"   // ENTITY_GPU_SLOT_COUNT（真源 EntityGPU.h → 契约头）
#include "module/descriptor/ubo/scene_ubo.glsl"

#extension GL_EXT_buffer_reference : enable
#extension GL_EXT_scalar_block_layout : enable
#extension GL_ARB_gpu_shader_int64 : enable
#extension GL_EXT_shader_explicit_arithmetic_types_int8 : enable
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : enable

// 行镜像：类型名与库内其他表镜像同族（CameraInfoData / ShadowInfoRef …）
struct EntityGPUData
{
    uint flags;                              // EntityGPUFlags 位或（Active=1 / Visible=2）
    uint8_t type[ENTITY_GPU_SLOT_COUNT];     // 槽 i != 0 ⇒ 实体有 ComponentType(i) 组件
    uint row[ENTITY_GPU_SLOT_COUNT];         // 槽 i 的 arena 行号；0 = 无（行 0 哨兵惯例）
    uint work_flags;                         // Bit 0: explicit whole-instance material override.
    float shadow_bias_multiplier;            // T3h 阴影 Bias 倍率事实（0=未上行/默认；消费规则同 CPU）
    uint shadow_receive;                     // T3h 接收阴影事实位（1=接收；0⇒消费端置 NoReceive）
    uint model_template_id;                  // T3.1 模型模板池行号（0 = 无模板 ⇒ 传统单实体路径）
    uint _pad_model;                         // T3.1 掩码 8B 对齐填充
    uint64_t model_part_mask;                // T3.1 部件可见位掩码（0 位 = 隐藏；默认全 1）
    uint custom_data_index;                  // T6.1 实例自定义数据行号（0 = 默认/无微调）
    uint prev_transform_id;                  // T6.1 上一帧世界变换行号（0 = 当帧兜底）
    uint entity_generation;                  // 稳定实体身份世代（0 = 未发布）
    uint8_t _pad[4];                         // 显式填充：载荷 124 B ⇒ 128 B 步长（对齐契约）
};

layout(buffer_reference, scalar, buffer_reference_align=64) readonly buffer EntityGPURef
{
    EntityGPUData rows[];
};

// 行数组本体：剔除循环的 index 是着色器手里的量 ⇒ 宏暴露 rows[]（camera 宏按下标
// 解引用的同族；下标不作答）。对齐按 128 B 行取 64。
#define entity_gpu_rows EntityGPURef(world_addresses.addr_entity_gpu).rows

#endif // HGL_ENTITY_GPU_GLSL
