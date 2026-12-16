#pragma once

#include <cstdint>
#include <cstddef>
#include <hgl/ecs/support/storage/ComponentTypeTable.h>

namespace hgl
{
    namespace ecs
    {
        /**
         * EntityGPU —— 实体的 **GPU 派生视图**（128 B 定长行）。
         *
         * 设计输入（不可擅改，见 `doc/future/entitygpu-and-ulrescene-design.md` §0.1）：
         *   · 基础形状 `flags(4) + type[16](16) + row[16](64) + work_flags(4)` = 88 B；
         *     `alignas(64)` 令行步长为 128 B，后续 GPU 派生事实只可占用尾部保留区；
         *   · 槽位语义 = **`ComponentType` 值**、**每类型最多一行**（P-3 拍板：与 `Entity::component_rows[16]` 1:1；
         *     A1(b) 2026-10-14 起实体侧的**掩码缓存字段已删** ⇒ 这里对应的是行表本身）；
         *   · `row[i] == 0` = 无（全仓「行 0 哨兵」惯例）；
         *   · **相机 / 阴影 / 可见性等世界级表不进本结构**（v2 §3 + P-6：相机参数留组件、世界相机表是派生视图）。
         *
         * 归属（设计稿 §2.2）：**世界私有** —— 实体属世界（`EntityManager` 的槽表/空闲栈都在世界内），
         * 落到设备级全局池会在多世界同帧互相覆盖同一批行（相机行当年踩过的同型坑）。
         * 派生表本体与 GLSL 镜像**等第一个真消费者**（GPU-Driven 读实体行 / GPGPU 场景查询）随设计稿的 T3 一起做。
         *
         * 写入者由实体生命周期/collect 按字段负责，GPU cull 与 meshlet 诊断按明确 ABI 读取；
         * 不提供通用 Has/Set/Get 包装，新增字段必须同时补齐发布点、GLSL 镜像和 parity 测试。
         */

        /// 实体级标志位（`flags`）；工作期派生位另见 `work_flags`
        enum class EntityGPUFlags : uint32_t
        {
            None    = 0,
            Active  = 1u << 0,      ///< 槽在用（实体销毁后清位）
            /// ⚠ **扁平派生位**：不继承祖先 —— 只镜像 `SetEntityVisible` 落在**这一个**实体上的值，
            /// 父不可见时后代此行仍可能为 1。消费者**不得仅凭它判定「该画」**：最终闸门 =
            /// 4-ID 表 `geometry_id == 0` 跳过 + 批标签 `0xFFFFFFFF` 跳过。
            /// 权威链（三种表示 / 两种极性 / 传播规则 / 已知失步）见 doc/visibility-authority-chain.md。
            Visible = 1u << 1,
        };

        /// `type` / `row` 的槽数（设计输入：16 槽）
        constexpr uint32_t kEntityGPUSlotCount = 16;

        /// 进 GPU 镜像的组件类型数 = min(类型数, 槽容量)。
        /// 超出槽容量的类型**只在 CPU 侧存在**（不写 `type[]/row[]`，GLSL 不可见）：
        /// 行形状（128 B 定长）与 GLSL 镜像逐字节不变，扩容只发生在 CPU 类型枚举一侧。
        constexpr uint32_t kEntityGPUMirroredTypeCount =
            (COMPONENT_TYPE_COUNT < kEntityGPUSlotCount) ? COMPONENT_TYPE_COUNT : kEntityGPUSlotCount;

        namespace detail
        {
            /// 槽容量扩容判据：越界类型必须是 **CPU-only**（`gpu_row_bytes == 0`，无 GPU 行）。
            /// 「每类型一槽」的前提对**有 GPU 行的类型**依然成立；若某越界类型要上 GPU，
            /// 本断言失败 ⇒ 那时才做真正的扩容设计（行形状 + GLSL 镜像 + parity 门同批改）。
            constexpr bool CheckGPUMirroredTypesFitSlots()
            {
                for (uint32_t i = kEntityGPUSlotCount; i < COMPONENT_TYPE_COUNT; ++i)
                    if (kComponentTypeTable[i].gpu_row_bytes != 0)
                        return false;

                return true;
            }
        }

        static_assert(detail::CheckGPUMirroredTypesFitSlots(),
                      "组件类型数超过 EntityGPU 的 16 槽：越界类型必须是 CPU-only（gpu_row_bytes=0，不进 GPU 镜像）。"
                      "若有 GPU 行的类型越界 ⇒ P-3「每类型一槽」前提失效，需先做扩容设计（行形状 + GLSL 镜像 + parity 门）。");

        /// 实体的 GPU 派生视图（128 B 定长行；CPU 权威是 `Entity` + 各类型行号）
        struct alignas(64) EntityGPU
        {
            uint32_t flags = 0;                     ///< `EntityGPUFlags` 位或
            uint8_t  type[kEntityGPUSlotCount] = {}; ///< 槽 i != 0 ⇒ 本实体有 `ComponentType(i)` 的组件
                                                    ///< （槽号已蕴含类型 ⇒ 该数组是**显式冗余**；按 v2 §3 保留，
                                                    ///<   便于着色器判空写法直观：`if (e.type[CT] != 0)`）
            uint32_t row [kEntityGPUSlotCount] = {}; ///< 槽 i 对应的 arena 行号；0 = 无
            uint32_t work_flags = 0;                ///< 预留工作期派生标志位（原 Bit 0 实例级材质覆盖已废除）

            // ── T3h：阴影接收事实（形态 B 接管的 GPU 通路，第一个真消费者）──────
            // 原尾部保留区划出 8 B：128 B 步长与 alignas(64) 不变（保留区
            // 划用不破坏契约）。写者 = collect 在「本项进批」判据点与 4-ID 表同行
            // 写入（ShadowProxy 是 CPU-only 组件，T2-c；这里放**事实**不放行号——
            // 组件行号对 GPU 无用，值进行才算接线）。
            // 消费规则现由**实体事实 → 剔除写行**两跳承担（原 CPU 批行写入段已随整族删除）；
            // 与 pcf_shadow.glsl 的约定同式：
            //   bias_multiplier <= 0 ⇒ 行里留 0，着色侧视 0 为引擎默认 1.0
            //   receive = 0 ⇒ 消费端写 kMaterialShadowFlagNoReceive
            float  shadow_bias_multiplier = 0.0f;   ///< 局部 Bias 倍率事实（0 = 未上行/默认）
            uint32_t shadow_receive       = 0;      ///< bit0 = 接收阴影（CanReceiveShadow）；bit1 = 内部测试排除自身请求

            // ── T3.1：GPU 模型模板引用事实（GPU 展开的入口判据）─────────────
            // 原尾部保留区再划出 12 B：**不新增字段承载组件行号**，只放事实
            //（与阴影事实同纪律——组件行号对 GPU 无用，值进行才算接线）。
            // 写者 = collect 的「本项进批」判据点（`EntityGPUTable::SetModelFacts`），
            // 消费者 = `entity_gpu_cull.glsl` 的展开分支（`template_id != 0` 才进入）。
            //   template_id == 0 ⇒ 走既有单实体路径（逐字节不变，零回归面）
            //   model_part_mask 的位 = 部件序号；0 位 = 该部件隐藏 ⇒ 全 1 = 全可见
            //   （位数 ≥ 64 的部件不受掩码约束，见 `ModelPartRow` 的展开循环）
            uint32_t model_template_id = 0;         ///< 模型模板池行号（0 = 无模板 ⇒ 传统单实体路径）
            uint32_t _pad_model        = 0;         ///< 对齐填充（mask 需 8B 对齐）
            uint64_t model_part_mask   = ~0ull;     ///< 部件可见位掩码（默认全 1；64 位上限）

            // ── T6.1：实例自定义数据与上一帧变换索引事实 ──────────────────────────
            // custom_data_index: 实例自定义数据行号（0 = 无微调/默认白色无自发光）
            // prev_transform_id: 上一帧世界变换行号（0 = 当帧兜底 / 刚生成无前帧位姿）
            uint32_t custom_data_index = 0;         ///< 实例自定义数据行号（0 = 默认/无微调）
            uint32_t prev_transform_id = 0;         ///< 上一帧世界变换行号（0 = 当帧兜底）

            // ── Hi-Z 诊断稳定身份 ────────────────────────────────────────────
            // 实体槽位复用时由 EntityID.generation 区分新旧实体；使用尾部 4 B，
            // 留下 4 B 对齐填充，不改变 128 B 行步长。
            uint32_t entity_generation = 0;         ///< EntityID generation（0 = 未发布）

            // ── Phase 3：GPU 蒙皮调色板偏移 ──────────────────────────────────
            // 占用原尾部 4 B 对齐填充（offset 124），128 B 行步长不变。
            // 值 = BoneMatrixPool 起始行号（0 = 无蒙皮）；由 collect 在进批判据点发布。
            uint32_t bone_palette_offset = 0;       ///< 蒙皮矩阵行区间起点（0 = 无/未分配）
        };

        static_assert(sizeof(EntityGPU) == 128,
                      "EntityGPU 必须 128 B：字段载荷 + 尾部对齐填充");
        static_assert(alignof(EntityGPU) == 64, "EntityGPU 必须 64 B 对齐（单实体命中缓存行）");
        static_assert(offsetof(EntityGPU, flags)      ==  0, "字段顺序/偏移被改动（GPU 侧镜像会错位）");
        static_assert(offsetof(EntityGPU, type)       ==  4, "字段顺序/偏移被改动");
        static_assert(offsetof(EntityGPU, row)        == 20, "字段顺序/偏移被改动");
        static_assert(offsetof(EntityGPU, work_flags) == 84, "字段顺序/偏移被改动");
        static_assert(offsetof(EntityGPU, shadow_bias_multiplier) == 88,
                      "阴影事实字段偏移被改动（_pad 划用后 GPU 镜像会错位）");
        static_assert(offsetof(EntityGPU, shadow_receive) == 92,
                      "阴影事实字段偏移被改动");
        static_assert(offsetof(EntityGPU, model_template_id) == 96,
                      "T3.1 模型模板事实偏移被改动（GPU 展开分支读它）");
        static_assert(offsetof(EntityGPU, model_part_mask) == 104,
                      "T3.1 部件掩码偏移被改动（8B 对齐要求）");
        static_assert(offsetof(EntityGPU, custom_data_index) == 112,
                      "T6.1 自定义数据索引偏移被改动");
        static_assert(offsetof(EntityGPU, prev_transform_id) == 116,
                      "T6.1 上一帧变换索引偏移被改动");
        static_assert(offsetof(EntityGPU, entity_generation) == 120,
                      "诊断实体世代偏移被改动");
        static_assert(offsetof(EntityGPU, bone_palette_offset) == 124,
                      "Phase 3 蒙皮调色板偏移被改动");
    }//namespace ecs
}//namespace hgl
