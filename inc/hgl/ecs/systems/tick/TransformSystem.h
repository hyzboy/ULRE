#pragma once

#include<hgl/render/vulkan/Device.h>
#include<hgl/ecs/core/system/System.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/support/transform/TransformID.h>
#include<vector>
#include<memory>
#include <hgl/type/UnorderedMap.h>
#include<cstdint>

namespace hgl::ecs
{
    class TransformAssignmentBuffer;
    class RenderPrimitiveSystem;
    /**
     * TransformSystem
     *
     * Centralized update for the world's transform rows.
        * - Updates dirty movable transforms per tick
        * - Static transforms are updated only on explicit call
     */
    class TransformSystem : public System
    {
    private:

        ECSContext* world = nullptr;
        bool updateMovable = true;
        TransformAssignmentBuffer* transform_buffer = nullptr;
        uint32_t last_static_count = 0;
        uint64_t last_static_change_seq = 0;   ///< 批 1.1 B4：上次上报的静态变更序号（独立于 matrixDirty）
        bool static_dirty = true;
        std::vector<TransformDataStorage::HandleID> static_handles;
        std::vector<TransformDataStorage::HandleID> dynamic_handles;
        // handle → **槽位**（B1b：不是名单排名；每帧由世界的槽位表派生，值本身稳定）
        hgl::UnorderedMap<TransformDataStorage::HandleID, uint32_t> static_slot_map;
        hgl::UnorderedMap<TransformDataStorage::HandleID, uint32_t> dynamic_slot_map;
        hgl::UnorderedMap<TransformDataStorage::HandleID, uint64_t> last_seen_version;
        hgl::UnorderedMap<TransformDataStorage::HandleID, uint64_t> last_uploaded_version;
        // W5 帧级 once：同帧多次调用（PhaseGraph pass 循环 + Line 管线）
        // 只执行一次全量提交——ring 段每帧填一次，所有 pass 读同一帧段；
        // 同 epoch 的后续重复调用走**版本增量路径**（帧内改值的写者如
        // LineRenderPipeline 自行 Update+Submit 的变更仍能落盘）。
        uint32_t last_full_fill_epoch = 0;    ///<最近一次全量填充时的 buffer 帧入口序号（0=未走过帧入口 ⇒ 恒全量）
        uint32_t last_static_slot_count = 0;  ///<上次调用时的静态槽位表长度（增减=结构变更 ⇒ 同帧也回全量）
        uint32_t last_dynamic_slot_count = 0; ///<上次调用时的可动槽位表长度


    public:

        TransformSystem(const std::string& name = "TransformSystem");
        ~TransformSystem() override;

    public:

        void SetWorld(ECSContext* w) { world = w; }
        TransformAssignmentBuffer* GetTransformBuffer() const { return transform_buffer; }

        void Update(float deltaTime) override;

        /// T3c-2b（B1）：把每个在用实体的 **L2W 行号**写进**世界实体行表**（`row[Transform]`）。
        /// 写者归**变换侧**：算式 `静态 1+slot / 动态 GetDynamicBaseIndex()+slot` 的输入
        /// （环布局 + 两个段预算）都是本系统的私有状态，世界拿不到也不该拿。
        /// 世界只负责"按脏行上传"（值变才标脏 ⇒ 同帧多次调用幂等）。
        void WriteEntityTransformRows();
        void UpdateStaticDirty();
        void SubmitTransformUpdates();

        void EnsureTransformBuffer();
        /// 动态段基址（B1b：预算决定，与槽位表无关）
        uint32_t GetDynamicBaseIndex() const;
        /// 上一帧动态段基址（TAA motion vector 前帧变换寻址）
        uint32_t GetPrevDynamicBaseIndex() const;
        uint32_t GetStaticCount() const { return static_cast<uint32_t>(static_handles.size()); }
        uint32_t GetDynamicCount() const { return static_cast<uint32_t>(dynamic_handles.size()); }
        /// 变换的**稳定槽位**（B1b）：`out_slot` = 段内槽位
        /// L2W 行号 = 静态 `1 + slot` / 动态 `GetDynamicBaseIndex() + slot`
        bool TryGetTransformSlot(TransformDataStorage::HandleID handle, bool movable, uint32_t& out_slot) const;
        void RefreshHandleOrder();

    private:

        /// 槽位表句柄身份是否相对上次提交发生变化（同大小替换/复用空洞也必须发现）。
        bool HasSlotLayoutChanged() const;
        bool ShouldUpdateTransform(const TransformID id, uint32_t update_mask);
        void MarkTransformSeen(const TransformID id);
        void UpdateTransformRow(const TransformID id);
    };
}//namespace hgl::ecs


