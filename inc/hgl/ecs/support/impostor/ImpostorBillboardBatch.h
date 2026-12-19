#pragma once

#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/scene/impostor/ImpostorBillboard.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>

#include<glm/glm.hpp>

namespace hgl::vk
{
    class Buffer;
}

namespace hgl::scene
{
    class GraphicsContext;
}

namespace hgl::ecs
{
    /// 把 ImpostorSnapshot 的 ShadedColor 纹理数组接入 InstanceRenderPipeline
    /// 的世界尺寸 Billboard 批次。每帧渲染某个观察相机前调用 UpdateForCamera，
    /// 逐实例按实际相机选择图层并更新朝向、尺寸与 UV 映射。
    class ImpostorBillboardBatch final
    {
    public:
        struct InstanceState
        {
            glm::mat4 model_to_world{ 1.0f };
            scene::impostor::ImpostorOutsidePolicy outside_policy =
                scene::impostor::ImpostorOutsidePolicy::FallbackToModel;
            scene::impostor::ImpostorBillboardQuad quad;
            scene::impostor::ImpostorStatusReason reason =
                scene::impostor::ImpostorStatusReason::None;
            bool fallback_to_model = true;
        };

    public:
        ImpostorBillboardBatch(scene::GraphicsContext *graphics,
                               InstanceRenderPipeline *pipeline,
                               SharedPtr<scene::impostor::ImpostorSnapshot> snapshot,
                               const char *debug_name = "ImpostorBillboard",
                               uint32_t capacity = 16u);
        ~ImpostorBillboardBatch();

        ImpostorBillboardBatch(const ImpostorBillboardBatch &) = delete;
        ImpostorBillboardBatch &operator=(const ImpostorBillboardBatch &) = delete;

        bool IsValid() const { return batch_index_ != UINT32_MAX && snapshot_ && texture_handle_.IsValid(); }
        uint32_t GetBatchIndex() const { return batch_index_; }
        SharedPtr<scene::impostor::ImpostorSnapshot> GetSnapshot() const { return snapshot_; }

        uint32_t AddInstance(const glm::mat4 &model_to_world,
                             scene::impostor::ImpostorOutsidePolicy policy =
                                 scene::impostor::ImpostorOutsidePolicy::FallbackToModel);
        bool SetInstanceTransform(uint32_t index, const glm::mat4 &model_to_world);
        bool SetInstancePolicy(uint32_t index, scene::impostor::ImpostorOutsidePolicy policy);
        bool UpdateForCamera(const scene::impostor::ImpostorBillboardCamera &camera);
        void SetEnabled(bool enabled);

        uint32_t GetInstanceCount() const;
        const InstanceState *GetInstanceState(uint32_t index) const;

    private:
        void ReleaseResources();

        scene::GraphicsContext *graphics_ = nullptr;
        InstanceRenderPipeline *pipeline_ = nullptr;
        SharedPtr<scene::impostor::ImpostorSnapshot> snapshot_;
        TextureHandle texture_handle_;
        TextureHandle impostor_channel_handles_[5]{};
        vk::Buffer *view_meta_buffer_ = nullptr;
        bool pbr_mode_ = false;
        uint32_t batch_index_ = UINT32_MAX;
        uint32_t capacity_ = 0u;
        ValueArray<InstanceState> instances_;
    };
}
