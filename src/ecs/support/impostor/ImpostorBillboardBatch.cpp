#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>

#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/log/Log.h>

DEFINE_LOGGER_MODULE(ECSImpostorBillboard)
USE_MODULE_LOGGER(ECSImpostorBillboard)

namespace hgl::ecs
{
    using namespace hgl::scene;
    using namespace hgl::scene::impostor;

    struct ImpostorViewMetaGpu
    {
        float right[4];
        float up[4];
        float direction[4];
        float center_half[4];
        float depth_range[4];
    };
    static_assert(sizeof(ImpostorViewMetaGpu) == 80u, "ImpostorViewMetaGpu must match GLSL ImpostorViewMeta");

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

        pbr_mode_ = snapshot_->spec.mode == ImpostorMaterialMode::PBRSurface;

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
            ReleaseResources();
            return;
        }

        if (pbr_mode_)
        {
            const ImpostorChannel channels[4] = {
                ImpostorChannel::BaseColor, ImpostorChannel::Normal,
                ImpostorChannel::Material, ImpostorChannel::Emissive
            };
            bool channels_ok = true;
            for (uint32_t k = 0u; k < 4u && channels_ok; ++k)
            {
                vk::Texture2DArray *channel_array = snapshot_->GetChannelTexture(channels[k]);
                if (!channel_array)
                {
                    channels_ok = false;
                    break;
                }
                impostor_channel_handles_[k] = tm->WrapTextureAsset(channel_array);
                channels_ok = impostor_channel_handles_[k].IsValid();
            }
            if (channels_ok && snapshot_->HasChannel(ImpostorChannel::Depth))
            {
                vk::Texture2DArray *depth_array = snapshot_->GetChannelTexture(ImpostorChannel::Depth);
                if (depth_array)
                {
                    impostor_channel_handles_[4] = tm->WrapTextureAsset(depth_array);
                    channels_ok = impostor_channel_handles_[4].IsValid();
                }
            }

            if (channels_ok)
            {
                const int view_count = snapshot_->layout.views.GetCount();
                ValueArray<ImpostorViewMetaGpu> meta;
                meta.Reserve(view_count);
                for (int i = 0; i < view_count; ++i)
                {
                    ImpostorViewMetaGpu row{};
                    const ImpostorCaptureView &view = snapshot_->layout.views[i];
                    const ImpostorViewFraming &framing = snapshot_->framings[i];
                    row.right[0] = view.right.x; row.right[1] = view.right.y; row.right[2] = view.right.z;
                    row.up[0] = view.up.x; row.up[1] = view.up.y; row.up[2] = view.up.z;
                    row.direction[0] = view.direction.x; row.direction[1] = view.direction.y; row.direction[2] = view.direction.z;
                    row.center_half[0] = framing.center.x; row.center_half[1] = framing.center.y;
                    row.center_half[2] = framing.center.z; row.center_half[3] = framing.half_extent;
                    row.depth_range[0] = framing.depth_min; row.depth_range[1] = framing.depth_max;
                    meta.Add(row);
                }
                vk::Device *device = graphics_->GetDevice();
                if (device && meta.GetCount() == view_count)
                {
                    AnsiString buffer_name = "ImpostorViewMeta_";
                    buffer_name += debug_name ? debug_name : "Batch";
                    view_meta_buffer_ = device->CreateSSBO(
                        buffer_name,
                        static_cast<VkDeviceSize>(meta.GetCount()) * sizeof(ImpostorViewMetaGpu),
                        meta.GetData());
                }
                if (!view_meta_buffer_)
                    channels_ok = false;
            }

            if (!channels_ok
             || !pipeline_->SetBatchImpostorPBR(
                    batch_index_,
                    impostor_channel_handles_[0], impostor_channel_handles_[1],
                    impostor_channel_handles_[2], impostor_channel_handles_[3],
                    impostor_channel_handles_[4],
                    view_meta_buffer_
                        ? graphics_->GetDevice()->GetBufferDeviceAddressAligned16(
                              view_meta_buffer_->GetGPUBuffer()->GetVkDeviceBuffer())
                        : 0u))
            {
                ReleaseResources();
                return;
            }
        }

        pipeline_->SetBatchEnabled(batch_index_, true);
    }

    void ImpostorBillboardBatch::ReleaseResources()
    {
        if (pipeline_ && batch_index_ != UINT32_MAX)
        {
            pipeline_->SetBatchEnabled(batch_index_, false);
            pipeline_->SetBatchShadowReceive(batch_index_, false);
            pipeline_->SetBatchCastShadow(batch_index_, false);
            pipeline_->ClearBatchImpostorPBR(batch_index_);
            pipeline_->SetBatchCoverage(batch_index_, InstanceRenderPipeline::InstanceCoverageMode::Opaque);
            pipeline_->ClearBatchTextureArray(batch_index_);
            if (!pipeline_->DestroyBatch(batch_index_))
                MLogWarningF(ECSImpostorBillboard, "Impostor Billboard 批次 %u 销毁失败", batch_index_);
            batch_index_ = UINT32_MAX;
        }

        if (TextureManager *tm = graphics_ ? graphics_->GetTextureManager() : nullptr)
        {
            auto retire = [&](TextureHandle &handle)
            {
                if (!handle.IsValid())
                    return;
                if (!tm->RetireTextureAssetOnQuiesce(handle, true, "ImpostorBillboardBatch released"))
                    MLogWarningF(ECSImpostorBillboard, "Impostor Billboard 包装纹理句柄退休失败，将在管理器释放时清理");
                handle = TextureHandle();
            };
            retire(texture_handle_);
            for (uint32_t k = 0u; k < 5u; ++k)
                retire(impostor_channel_handles_[k]);
        }

        if (view_meta_buffer_)
        {
            vk::BufferLifecycleAccess::Destroy(view_meta_buffer_);
            view_meta_buffer_ = nullptr;
        }
        instances_.Clear();
        snapshot_ = nullptr;
        pbr_mode_ = false;
    }

    ImpostorBillboardBatch::~ImpostorBillboardBatch()
    {
        ReleaseResources();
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
