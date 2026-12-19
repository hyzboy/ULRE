#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>

#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/log/Log.h>

DEFINE_LOGGER_MODULE(ECSImpostorBillboard)
USE_MODULE_LOGGER(ECSImpostorBillboard)

namespace hgl::ecs
{
    using namespace hgl::scene;
    using namespace hgl::scene::impostor;

    ImpostorBillboardBatch::ImpostorBillboardBatch(GraphicsContext *graphics,
                                                   InstanceRenderPipeline *pipeline,
                                                   SharedPtr<ImpostorSnapshot> snapshot,
                                                   const char *debug_name,
                                                   const uint32_t capacity)
        : graphics_(graphics)
        , pipeline_(pipeline)
        , snapshot_(snapshot)
        , capacity_(capacity)
    {
        if (!graphics_ || !pipeline_ || !snapshot_ || !snapshot_->IsValid() || capacity_ == 0u)
            return;

        vk::Texture2DArray *array = snapshot_->GetChannelTexture(ImpostorChannel::ShadedColor);
        TextureManager *tm = graphics_->GetTextureManager();
        if (!array || !tm)
            return;

        ssbo::InstanceTransformBatchConfig config;
        config.orientation = ssbo::InstanceOrientationMode::World;
        config.size = ssbo::InstanceSizeMode::World;
        config.mobility = ssbo::InstanceBatchMobility::Dynamic;

        batch_index_ = pipeline_->CreateBatch(config, capacity_, debug_name, false, InstancePrimitiveType::Square);
        if (batch_index_ == UINT32_MAX)
            return;

        texture_handle_ = tm->WrapTextureAsset(array);
        if (!texture_handle_.IsValid()
         || !pipeline_->SetBatchTextureArray(batch_index_, texture_handle_)
         || !pipeline_->SetBatchCoverage(batch_index_, InstanceRenderPipeline::InstanceCoverageMode::AlphaTest)
         || !pipeline_->SetBatchCastShadow(batch_index_, false)
         || !pipeline_->SetBatchShadowReceive(batch_index_, false))
        {
            pipeline_->SetBatchCoverage(batch_index_, InstanceRenderPipeline::InstanceCoverageMode::Opaque);
            pipeline_->DestroyBatch(batch_index_);
            batch_index_ = UINT32_MAX;
            if (texture_handle_.IsValid())
                tm->RetireTextureAssetOnQuiesce(texture_handle_, true, "ImpostorBillboardBatch bind failed");
            texture_handle_ = TextureHandle();
            return;
        }
        pipeline_->SetBatchEnabled(batch_index_, true);
    }

    ImpostorBillboardBatch::~ImpostorBillboardBatch()
    {
        if (pipeline_ && batch_index_ != UINT32_MAX)
        {
            pipeline_->SetBatchEnabled(batch_index_, false);
            pipeline_->SetBatchShadowReceive(batch_index_, false);
            pipeline_->SetBatchCastShadow(batch_index_, false);
            pipeline_->SetBatchCoverage(batch_index_, InstanceRenderPipeline::InstanceCoverageMode::Opaque);
            pipeline_->ClearBatchTextureArray(batch_index_);
            if (!pipeline_->DestroyBatch(batch_index_))
                MLogWarningF(ECSImpostorBillboard, "Impostor Billboard 批次 %u 销毁失败", batch_index_);
            batch_index_ = UINT32_MAX;
        }

        if (texture_handle_.IsValid())
        {
            if (TextureManager *tm = graphics_ ? graphics_->GetTextureManager() : nullptr)
            {
                if (!tm->RetireTextureAssetOnQuiesce(texture_handle_, true, "ImpostorBillboardBatch destroyed"))
                    MLogWarningF(ECSImpostorBillboard, "Impostor Billboard 包装纹理句柄退休失败，将在管理器释放时清理");
            }
            texture_handle_ = TextureHandle();
        }
        instances_.Clear();
        snapshot_ = nullptr;
    }

    uint32_t ImpostorBillboardBatch::AddInstance(const glm::mat4 &model_to_world,
                                                 const ImpostorOutsidePolicy policy)
    {
        if (!IsValid() || GetInstanceCount() >= capacity_)
            return UINT32_MAX;

        ssbo::InstanceTransformRow hidden;
        hidden.scale[0] = hidden.scale[1] = hidden.scale[2] = 0.0f;
        const uint32_t pipeline_index = pipeline_->AddBatchInstance(batch_index_, hidden);
        const uint32_t index = static_cast<uint32_t>(instances_.GetCount());
        if (pipeline_index != index)
        {
            if (pipeline_index != scene::InstanceBatch::InvalidInstanceIndex)
                MLogErrorF(ECSImpostorBillboard, "Impostor Billboard 实例索引错位：pipeline=%u local=%u",
                           pipeline_index, index);
            return UINT32_MAX;
        }

        InstanceState state;
        state.model_to_world = model_to_world;
        state.outside_policy = policy;
        state.fallback_to_model = true;
        instances_.Add(state);
        return index;
    }

    bool ImpostorBillboardBatch::SetInstanceTransform(const uint32_t index, const glm::mat4 &model_to_world)
    {
        if (index >= GetInstanceCount())
            return false;
        instances_.GetData()[index].model_to_world = model_to_world;
        return true;
    }

    bool ImpostorBillboardBatch::SetInstancePolicy(const uint32_t index, const ImpostorOutsidePolicy policy)
    {
        if (index >= GetInstanceCount())
            return false;
        instances_.GetData()[index].outside_policy = policy;
        return true;
    }

    bool ImpostorBillboardBatch::UpdateForCamera(const ImpostorBillboardCamera &camera)
    {
        if (!IsValid())
            return false;

        bool all_rows_updated = true;
        const int count = instances_.GetCount();
        for (int i = 0; i < count; ++i)
        {
            InstanceState *state = &instances_.GetData()[i];
            ImpostorBillboardQuad quad;
            ImpostorStatusReason reason = ImpostorStatusReason::None;
            const bool built = BuildImpostorBillboardQuad(*snapshot_, state->model_to_world,
                                                          camera, state->outside_policy, quad, &reason);
            state->quad = quad;
            state->reason = reason;
            state->fallback_to_model = !built || !quad.draw_billboard;

            ssbo::InstanceTransformRow row;
            if (built && quad.draw_billboard && ApplyImpostorBillboardRow(quad, row))
            {
                if (!pipeline_->SetBatchInstance(batch_index_, static_cast<uint32_t>(i), row))
                    all_rows_updated = false;
            }
            else
            {
                // 回退原模型：该 Billboard 实例以零尺寸隐藏，调用方保留真实模型绘制。
                row = ssbo::InstanceTransformRow();
                const glm::vec3 fallback_center = built
                    ? quad.world_center
                    : glm::vec3(state->model_to_world * glm::vec4(
                        (snapshot_->bounds.min + snapshot_->bounds.max) * 0.5f, 1.0f));
                row.position[0] = fallback_center.x;
                row.position[1] = fallback_center.y;
                row.position[2] = fallback_center.z;
                row.scale[0] = row.scale[1] = row.scale[2] = 0.0f;
                row.texture_layer = 0u;
                if (!pipeline_->SetBatchInstance(batch_index_, static_cast<uint32_t>(i), row))
                    all_rows_updated = false;
            }
        }
        return all_rows_updated;
    }

    void ImpostorBillboardBatch::SetEnabled(const bool enabled)
    {
        if (pipeline_ && batch_index_ != UINT32_MAX)
            pipeline_->SetBatchEnabled(batch_index_, enabled);
    }

    uint32_t ImpostorBillboardBatch::GetInstanceCount() const
    {
        return static_cast<uint32_t>(instances_.GetCount());
    }

    const ImpostorBillboardBatch::InstanceState *ImpostorBillboardBatch::GetInstanceState(const uint32_t index) const
    {
        return index < GetInstanceCount() ? &instances_.GetData()[index] : nullptr;
    }
}
