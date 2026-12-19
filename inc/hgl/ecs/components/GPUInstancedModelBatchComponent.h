#include<hgl/vk/VkFwd.h>
#pragma once
// GPUInstancedModelBatchComponent.h —— 单实体承载海量同模板实例（落地计划 T2.2）
//
// 场景:植被林、石块堆这类「一个逻辑实体 = 数千份相同模型」的批次。传统做法要
// new 数千个实体/组件;本组件让一个实体持一份紧凑的实例矩阵数组(CPU 权威),
// 上传后由 GPU 展开成逐部件实例绘制(T3 接收集/上传路径)。
//
// 数据面二选一:
//   · CPU 权威:`cpu_matrices`(ValueArray 连续排布,脏时整段重传);
//   · GPU 权威:`device_matrices` 外部设备缓冲(观察者持有,组件只借指针;
//     非空时优先于 cpu_matrices 使用)。
// 两者皆空 ⇒ 批次不参与展开。
//
// 线程契约:只在主线程读写;帧内上传由收集系统消费(T3 接线)。

#include <hgl/ecs/core/entity/ComponentRow.h>
#include <hgl/math/Matrix.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/String.h>
#include <hgl/scene/impostor/ImpostorJob.h>
#include <hgl/type/Smart.h>

namespace hgl
{

}

namespace hgl::ecs
{
    /**
     * @brief 海量实例化批次组件(CPU-only:无 GPU 行,gpu_row_bytes = 0)。
     */
    struct GPUInstancedModelBatchComponent : public ComponentRow
    {
        // ── 核心 ──────────────────────────────────────────────────────────
        uint32_t template_id = 0;   ///< 批次统一引用的模板池行 ID(0 = 无效)
        uint32_t material_runtime_row = 0xFFFFFFFFu; ///< uses_instance_material 模板的共享材质行
        /// 可选：批次级 Impostor 发布资产 URI；为空时全部实例保持真实模型。
        AnsiString impostor_asset_uri;
        /// 可选：由外部资产系统预解析的快照；设置后优先于 URI 异步加载。
        SharedPtr<scene::impostor::ImpostorSnapshot> impostor_snapshot;
        float lod_enter_screen_ratio = 0.10f;
        float lod_exit_screen_ratio = 0.14f;
        bool enable_dither_crossfade = false;
        /// 远处世界尺寸 Impostor 独立投影；不支持或失败时整个批次回退真实模型。
        bool impostor_cast_shadow = true;

        // ── CPU 权威实例矩阵(连续紧凑)───────────────────────────────────
        hgl::ValueArray<math::Matrix4f> cpu_matrices;
        /// 可选稳定实例 ID（与 cpu_matrices 一一对应，0 = 未提供/未分配）。
        /// 提供且唯一非零时，批次 LOD 迟滞状态按 ID 迁移，重排/删改不会串用；
        /// 未提供或重复时退化为按槽位，数量变化即重新从真实模型开始。
        hgl::ValueArray<uint64_t> instance_ids;
        bool cpu_dirty = true;      ///< 上传节流:置位才重传 GPU(T3 消费)

        // ── GPU 权威外部设备缓冲(可空;非空时优先)───────────────────────
        vk::Buffer *device_matrices = nullptr;
        uint32_t device_instance_count = 0;   ///< 外部缓冲内的实例数

        // ── 预留插槽(空壳,字段即 ABI,后续阶段接消费者)───────────────────
        uint32_t custom_data_index = 0;   ///< 批次自定义数据行(逐实例颜色/材质微调,T4 接)

        GPUInstancedModelBatchComponent() = default;

        /// 非虚(T2-c:组件行里没有 vptr);析构由池显式调用。
        /// 注意:`device_matrices` 是借用指针,组件不释放;`cpu_matrices`
        /// 随 ValueArray 自身析构回收。
        ~GPUInstancedModelBatchComponent() = default;

        /// 当前生效的实例数(GPU 权威优先)。
        uint32_t GetInstanceCount() const
        {
            return device_matrices ? device_instance_count
                                   : static_cast<uint32_t>(cpu_matrices.GetCount());
        }

        // ── CPU 侧批量操作 ────────────────────────────────────────────────
        void SetMatrixAt(uint32_t index, const math::Matrix4f &m)
        {
            if (index < static_cast<uint32_t>(cpu_matrices.GetCount()))
            {
                cpu_matrices.GetData()[index] = m;
                cpu_dirty = true;
            }
        }

        /// stable_id 为 0 表示该槽位没有稳定身份（批次按无 ID 退化规则处理）。
        void AddMatrix(const math::Matrix4f &m, uint64_t stable_id = 0u)
        {
            cpu_matrices.Add(m);
            while (instance_ids.GetCount() < cpu_matrices.GetCount())
                instance_ids.Add(0u);
            instance_ids[cpu_matrices.GetCount() - 1] = stable_id;
            cpu_dirty = true;
        }

        void SetInstanceId(uint32_t index, uint64_t stable_id)
        {
            if (index >= static_cast<uint32_t>(cpu_matrices.GetCount()))
                return;
            while (instance_ids.GetCount() < cpu_matrices.GetCount())
                instance_ids.Add(0u);
            instance_ids[index] = stable_id;
        }

        void RemoveMatrixAt(uint32_t index)
        {
            if (index >= static_cast<uint32_t>(cpu_matrices.GetCount()))
                return;
            cpu_matrices.Delete(index);
            if (index < static_cast<uint32_t>(instance_ids.GetCount()))
                instance_ids.Delete(index);
            cpu_dirty = true;
        }

        void ClearMatrices()
        {
            cpu_matrices.Clear();
            instance_ids.Clear();
            cpu_dirty = true;
        }
    };

    /// T2-c:登记类型号(**CPU-only**:无 GPU 行、不写 `EntityGPU.row[]`)。
    template<> struct ComponentTypeOf<GPUInstancedModelBatchComponent> { static constexpr ComponentType value = ComponentType::GPUInstancedModelBatch; };
}//namespace hgl::ecs
