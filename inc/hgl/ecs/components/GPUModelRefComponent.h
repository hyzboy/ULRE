#pragma once
// GPUModelRefComponent.h —— 「这个实体引用一个 GPU 常驻模型模板」的 ECS 声明（落地计划 T2.1）
//
// 与 `ModelRefComponent`（CPU 装配请求/进度载体）不同，本组件是**渲染侧引用**：
// 模板（几何树 + 部件行）已由 `ModelTemplateManager::RegisterModelTemplate` 常驻
// VRAM 模板池，实体只持一个 `template_id`；一帧里场景多一个模型 = 实体树上加一行，
// 部件展开、LOD/阴影分流、逐部件剔除全部在 GPU 内完成（见 entity_gpu_cull.glsl）。
//
// 变换口径：本组件**不**存 TRS。实体 L2W 走常规 Transform 管线（静态挂
// `Mobility::Static`、动态挂 `Mobility::Movable`），GPU 展开时以 L2W × 部件
// local_matrix 合成部件世界矩阵，CPU 不再遍历子零件。
//
// 线程契约：只在主线程读写（与其它组件一致）。

#include <hgl/ecs/core/entity/ComponentRow.h>
#include <hgl/core/ResourceHandle.h>

namespace hgl::ecs
{
    /**
     * @brief 单实体模型引用组件（CPU-only：无 GPU 行，gpu_row_bytes = 0）。
     *
     * 无虚表。可见性掩码按部件位压缩，超过 64 个部件的模板只掩码前 64 个（其余恒可见）。
     *
     * P2-3：跨帧身份改为 `ModelTemplateHandle`（代际句柄），`template_id` 只是
     * **解析结果**。模板行号在归还后会被下一个模板复用（ABA），旧实体拿旧行号会
     * 静默画成别人的模型；句柄在行归还时立即失效，`GetTemplateID()` 随之返回
     * `kInvalidModelTemplateID`，消费方据此跳过该实体，不会画错。
     */
    struct GPUModelRefComponent : public ComponentRow
    {
    private:
        /// 模板行号的代际身份（权威）。无效 ⇒ 走 `legacy_template_id` 的旧语义。
        ModelTemplateHandle template_handle;

        /**
         * 旧语义行号：**只在设置时拿不到注册表**（例如无图形上下文的测试/离屏装配）
         * 时使用。这种情况下无法把行号升级为可失效的句柄，只能沿用改造前
         * 「调用方保证行号仍有效」的约定 —— 与改造前行为逐字一致。
         */
        uint32_t legacy_template_id = 0;

        bool automatically_normalized = false; ///< Collector owns the primitive-to-template binding.

    public:
        /**
         * 「无句柄时怎么取值」的判据结果（rh5-template-links / 模型模板身份 P0）。
         *
         * 裸行号 `legacy_template_id` **不含代际**：一旦注册表就绪，按该行号查到的当前
         * 身份可能是**复用同一行号的别的模板**（ABA），无法证明它仍指原模板。因此绝不能
         * 靠「旧行号查当前句柄」来延后升级。判据为两态：
         *   · `UseLegacyID` —— 当前仍拿不到注册表（离屏装配 / 无图形上下文的测试）：
         *                        沿用改造前「调用方保证行号有效」的离屏约定（非生产兼容桥）；
         *   · `NoTemplate`  —— 注册表可用：裸行号无法证明历史归属 ⇒ 视为无模板、该实体跳过
         *                        （fail-closed）。生产持久引用应在绑定时即携带原始句柄。
         */
        enum class LegacyTemplateDecision : uint8_t
        {
            UseLegacyID = 0,
            NoTemplate,
        };

        /// 纯判据（不碰注册表）：取值来源只取决于「注册表是否可用」。
        /// `legacy_id` / `upgraded_handle` 刻意不参与判据 —— 当前行 occupant 的身份
        /// 不能证明历史归属（见上），保留参数仅为调用点签名稳定。
        static LegacyTemplateDecision DecideLegacyTemplate(const uint32_t /*legacy_id*/,
                                                           const bool registry_available,
                                                           const ModelTemplateHandle /*upgraded_handle*/)
        {
            return registry_available ? LegacyTemplateDecision::NoTemplate
                                      : LegacyTemplateDecision::UseLegacyID;
        }

        /// 是否仍停留在旧语义行号（诊断：非 0 说明有绑定从未升级为身份）
        bool UsesLegacyTemplateID() const
        {
            return !template_handle.IsValid() && legacy_template_id != 0u;
        }

        /// 模板行号（**每次解析**）：句柄失效 / 无注册表 ⇒ `kInvalidModelTemplateID`。
        uint32_t GetTemplateID() const;

        /// 代际句柄（权威身份）；走旧语义时无效。
        ModelTemplateHandle GetTemplateHandle() const { return template_handle; }

        bool IsAutomaticallyNormalized() const { return automatically_normalized; }

        /// 按行号绑定：能拿到注册表 ⇒ 自动升级为句柄；否则退回旧语义行号。
        void SetTemplateBinding(uint32_t id, bool automatic = false);

        /// 按句柄绑定（推荐：调用点已有 `GlobalSSBOBufferRegistry` 时用这个）。
        void SetTemplateBindingHandle(ModelTemplateHandle handle, bool automatic = false);

        // ── 可见性 ────────────────────────────────────────────────────────
        /// 动态事实：完整收集和快路径每帧重发布，直接写入不影响拓扑。
        uint64_t part_visibility_mask = 0xFFFFFFFFFFFFFFFFull;

        // ── 预留插槽（空壳，字段即 ABI，后续阶段接消费者）─────────────────
        /// 实例自定义数据行（逐实例颜色/材质微调）。
        /// 消费者：`hgl::scene::ssbo::InstanceCustomData`（见 `InstanceCustomData.h`），
        /// 行 ID 0 保留为「无自定义数据」哨兵（`kInstanceCustomDataNone`），
        /// 非 0 时按行号索引到自定义数据池，由着色器与本实体的展开实例对齐读取。
        uint32_t custom_data_index  = 0;
        uint32_t prev_transform_id  = 0;  ///< TAA motion vector 前帧变换行（T4 接）
        /// Runtime LOD crossfade state: selects the complementary dither model
        /// variant when custom_color.a carries the model coverage weight.
        bool crossfade_dither_active = false;

        GPUModelRefComponent() = default;
        GPUModelRefComponent(const GPUModelRefComponent &) = delete;
        GPUModelRefComponent &operator=(const GPUModelRefComponent &) = delete;

        /// 非虚（T2-c：组件行里没有 vptr）；析构由池显式调用
        ~GPUModelRefComponent() = default;
        void OnDetach();

        // ── 掩码操作 ──────────────────────────────────────────────────────
        void HidePart(uint32_t index)
        {
            if (index < 64u) part_visibility_mask &= ~(1ull << index);
        }

        void ShowPart(uint32_t index)
        {
            if (index < 64u) part_visibility_mask |= (1ull << index);
        }

        void ShowAllParts() { part_visibility_mask = 0xFFFFFFFFFFFFFFFFull; }

        bool IsPartVisible(uint32_t index) const
        {
            return index >= 64u || (part_visibility_mask & (1ull << index)) != 0ull;
        }
    };

    /// T2-c：登记类型号（**CPU-only**：无 GPU 行、不写 `EntityGPU.row[]`）。
    template<> struct ComponentTypeOf<GPUModelRefComponent> { static constexpr ComponentType value = ComponentType::GPUModelRef; };
}//namespace hgl::ecs
