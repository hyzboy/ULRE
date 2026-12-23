#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include "../instance/InstanceBatchInternalAccess.h"
#include<hgl/ecs/support/render/RenderProfileRuntime.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/core/CredentialRetireBook.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/log/Log.h>
#include<cmath>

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

    namespace
    {
        ssbo::InstanceTransformBatchConfig MakeBatchConfig()
        {
            ssbo::InstanceTransformBatchConfig config;
            config.orientation = ssbo::InstanceOrientationMode::World;
            config.size = ssbo::InstanceSizeMode::World;
            config.mobility = ssbo::InstanceBatchMobility::Dynamic;
            return config;
        }

        ssbo::InstanceTransformRow MakeHiddenRow(const ImpostorBillboardBatch::InstanceState &state)
        {
            ssbo::InstanceTransformRow row;
            const glm::vec3 center = glm::vec3(state.model_to_world * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
            row.position[0] = center.x;
            row.position[1] = center.y;
            row.position[2] = center.z;
            row.scale[0] = row.scale[1] = row.scale[2] = 0.0f;
            row.texture_layer = 0u;
            return row;
        }

        // 与 ImpostorBillboardBatch::AddInstance 的默认 InstanceState 一致（glm 成员保持零初始化）。
        void InitDefaultState(ImpostorBillboardBatch::InstanceState &state,
                              const glm::mat4 &model_to_world,
                              const ImpostorOutsidePolicy policy)
        {
            state = ImpostorBillboardBatch::InstanceState();
            state.model_to_world = model_to_world;
            state.outside_policy = policy;
            state.fallback_to_model = true;
            state.reason = ImpostorStatusReason::None;
        }

        bool ValidateSnapshotForConsumer(const SharedPtr<ImpostorSnapshot> &snapshot,
                                         ImpostorStatusReason *out_reason)
        {
            if (!snapshot || snapshot->snapshot_id == 0u || snapshot->job_id == 0u
             || !snapshot->owner || snapshot->spec.width == 0u || snapshot->spec.height == 0u)
            {
                if (out_reason) *out_reason = ImpostorStatusReason::ResourceNotReady;
                return false;
            }
            if (snapshot->spec.schema != kImpostorSpecSchema
             || (snapshot->spec.mode != ImpostorMaterialMode::FixedColor
              && snapshot->spec.mode != ImpostorMaterialMode::PBRSurface)
             || !snapshot->IsValid())
            {
                if (out_reason) *out_reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            if (out_reason) *out_reason = ImpostorStatusReason::None;
            return true;
        }
    }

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
        if (debug_name && debug_name[0] != '\0')
            debug_name_ = debug_name;
        last_reason_ = ImpostorStatusReason::None;
        if (!graphics_ || !pipeline_ || capacity_ == 0u)
        {
            last_reason_ = ImpostorStatusReason::InvalidSpec;
            return;
        }
        if (!ValidateSnapshotForConsumer(snapshot_, &last_reason_))
        {
            if (last_reason_ == ImpostorStatusReason::None)
                last_reason_ = ImpostorStatusReason::ResourceNotReady;
            return;
        }
        if (!AcquireSnapshotResources(snapshot_, resources_, &last_reason_))
            return;

        ViewSlot slot;
        slot.batch_index = InstanceBatchInternalAccess::CreateBatch(pipeline_, MakeBatchConfig(), capacity_, debug_name, false,
                                                  InstancePrimitiveType::Square);
        if (slot.batch_index == UINT32_MAX)
        {
            RetireResourceSet(resources_);
            last_reason_ = ImpostorStatusReason::GpuFailed;
            return;
        }
        if (!ApplyResourceSetToBatch(slot.batch_index, resources_))
        {
            InstanceBatchInternalAccess::DestroyBatch(pipeline_, slot.batch_index);
            RetireResourceSet(resources_);
            last_reason_ = ImpostorStatusReason::GpuFailed;
            return;
        }

        views_.Add(slot);
        view_states_.Resize(static_cast<int>(capacity_));
        bound_view_ = 0u;
        enabled_ = true;
        InstanceBatchInternalAccess::SetBatchEnabled(pipeline_, slot.batch_index, true);
        last_reason_ = ImpostorStatusReason::None;
    }

    bool ImpostorBillboardBatch::IsValid() const
    {
        if (!graphics_ || !pipeline_ || !snapshot_ || !snapshot_->IsValid()
         || !resources_.shaded.IsValid() || views_.IsEmpty())
            return false;
        const int view_count = views_.GetCount();
        for (int i = 0; i < view_count; ++i)
            if (views_.GetData()[i].batch_index == UINT32_MAX
             || !InstanceBatchInternalAccess::GetBatch(pipeline_, views_.GetData()[i].batch_index))
                return false;
        return true;
    }

    uint32_t ImpostorBillboardBatch::GetBatchIndex() const
    {
        return views_.IsEmpty() ? UINT32_MAX : views_.GetData()[0].batch_index;
    }

bool ImpostorBillboardBatch::IsPipelineBatchCastShadow(const uint32_t batch_index) const
{
    return pipeline_ && InstanceBatchInternalAccess::GetBatchCastShadow(pipeline_, batch_index);
}

bool ImpostorBillboardBatch::IsPipelineBatchImpostorShadow(const uint32_t batch_index) const
{
    return pipeline_ && InstanceBatchInternalAccess::GetBatchImpostorShadow(pipeline_, batch_index);
}

bool ImpostorBillboardBatch::IsPipelineBatchShadowProjectionOnly(const uint32_t batch_index) const
{
    return pipeline_ && InstanceBatchInternalAccess::GetBatchShadowProjectionOnly(pipeline_, batch_index);
}

    bool ImpostorBillboardBatch::AcquireSnapshotResources(const SharedPtr<ImpostorSnapshot> &snapshot,
                                                          SnapshotResourceSet &out,
                                                          ImpostorStatusReason *out_reason)
    {
        out = SnapshotResourceSet();
        if (!ValidateSnapshotForConsumer(snapshot, out_reason))
            return false;

        TextureManager *tm = graphics_ ? graphics_->GetTextureManager() : nullptr;
        ::hgl::render::vulkan::Device *device = graphics_ ? graphics_->GetDevice() : nullptr;
        if (!tm || !device)
        {
            if (out_reason) *out_reason = ImpostorStatusReason::ResourceNotReady;
            return false;
        }

        ::hgl::render::vulkan::Texture2DArray *shaded = snapshot->GetChannelTexture(ImpostorChannel::ShadedColor);
        if (!shaded)
        {
            if (out_reason) *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }
        out.shaded = tm->WrapTextureAsset(shaded);
        if (!out.shaded.IsValid())
        {
            if (out_reason) *out_reason = ImpostorStatusReason::ResourceNotReady;
            return false;
        }

        out.pbr = snapshot->spec.mode == ImpostorMaterialMode::PBRSurface;
        if (out.pbr)
        {
            static const ImpostorChannel kPbrChannels[4] = {
                ImpostorChannel::BaseColor,
                ImpostorChannel::Normal,
                ImpostorChannel::Material,
                ImpostorChannel::Emissive,
            };
            for (uint32_t k = 0u; k < 4u; ++k)
            {
                ::hgl::render::vulkan::Texture2DArray *tex = snapshot->GetChannelTexture(kPbrChannels[k]);
                if (!tex)
                {
                    RetireResourceSet(out);
                    if (out_reason) *out_reason = ImpostorStatusReason::InvalidSpec;
                    return false;
                }
                out.channels[k] = tm->WrapTextureAsset(tex);
                if (!out.channels[k].IsValid())
                {
                    RetireResourceSet(out);
                    if (out_reason) *out_reason = ImpostorStatusReason::ResourceNotReady;
                    return false;
                }
            }
            if (snapshot->spec.depth == ImpostorDepthEncoding::Unorm8)
            {
                ::hgl::render::vulkan::Texture2DArray *depth_tex = snapshot->GetChannelTexture(ImpostorChannel::Depth);
                if (!depth_tex)
                {
                    RetireResourceSet(out);
                    if (out_reason) *out_reason = ImpostorStatusReason::InvalidSpec;
                    return false;
                }
                out.channels[4] = tm->WrapTextureAsset(depth_tex);
                if (!out.channels[4].IsValid())
                {
                    RetireResourceSet(out);
                    if (out_reason) *out_reason = ImpostorStatusReason::ResourceNotReady;
                    return false;
                }
            }

            const int view_count = snapshot->layout.views.GetCount();
            ::hgl::render::vulkan::Texture2DArray *depth_arr = snapshot->GetChannelTexture(ImpostorChannel::Depth);
            const bool depth_has_coverage = depth_arr && depth_arr->GetFormat() != PF_R8UN;
            ValueArray<ImpostorViewMetaGpu> meta;
            meta.Reserve(view_count);
            for (int i = 0; i < view_count; ++i)
            {
                ImpostorViewMetaGpu row{};
                const ImpostorCaptureView &view = snapshot->layout.views[i];
                const ImpostorViewFraming &framing = snapshot->framings[i];
                row.right[0] = view.right.x; row.right[1] = view.right.y; row.right[2] = view.right.z;
                row.up[0] = view.up.x; row.up[1] = view.up.y; row.up[2] = view.up.z;
                row.direction[0] = view.direction.x; row.direction[1] = view.direction.y; row.direction[2] = view.direction.z;
                row.center_half[0] = framing.center.x; row.center_half[1] = framing.center.y;
                row.center_half[2] = framing.center.z; row.center_half[3] = framing.half_extent;
                row.depth_range[0] = framing.depth_min; row.depth_range[1] = framing.depth_max;
                row.depth_range[2] = depth_has_coverage ? 1.0f : 0.0f;
                row.depth_range[3] = snapshot->spec.alpha_cutoff;
                meta.Add(row);
            }
            BufferManager *bm = graphics_ ? graphics_->GetBufferManager() : nullptr;
            if (!bm)
            {
                RetireResourceSet(out);
                if (out_reason) *out_reason = ImpostorStatusReason::ResourceNotReady;
                return false;
            }
            AnsiString buffer_name = "ImpostorViewMeta_";
            buffer_name += snapshot->spec.name;
            const ::hgl::render::vulkan::BufferUsageFlags usage = ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer
                                             | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;
            const ::hgl::render::vulkan::ObjectNameBuilder name_builder(buffer_name.c_str());
            out.meta_handle = bm->CreateDeviceBuffer(
                name_builder,
                usage,
                static_cast<VkDeviceSize>(meta.GetCount()) * sizeof(ImpostorViewMetaGpu),
                meta.GetData(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto,
                ::hgl::render::vulkan::SharingMode::Exclusive);
            out.meta_addr = out.meta_handle.IsValid()
                ? bm->GetDeviceBufferAddressAligned16(out.meta_handle).Resolve()
                : 0u;
            if (!out.meta_handle.IsValid() || out.meta_addr == 0u || meta.GetCount() != view_count)
            {
                RetireResourceSet(out);
                if (out_reason) *out_reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
        }

        if (out_reason) *out_reason = ImpostorStatusReason::None;
        return true;
    }

    bool ImpostorBillboardBatch::ApplyResourceSetToBatch(const uint32_t batch_index,
                                                         const SnapshotResourceSet &resources)
    {
        if (!pipeline_ || batch_index == UINT32_MAX
         || !resources.shaded.IsValid())
            return false;
        if (!InstanceBatchInternalAccess::SetBatchTextureArray(pipeline_, batch_index, resources.shaded)
         || !InstanceBatchInternalAccess::SetBatchCoverage(pipeline_, batch_index, InstanceRenderPipeline::InstanceCoverageMode::AlphaTest)
         || !InstanceBatchInternalAccess::SetBatchImpostorShadow(pipeline_, batch_index, false)
         || !InstanceBatchInternalAccess::SetBatchShadowReceive(pipeline_, batch_index, false))
            return false;

        if (!resources.pbr)
        {
            InstanceBatchInternalAccess::ClearBatchImpostorPBR(pipeline_, batch_index);
            return InstanceBatchInternalAccess::SetBatchImpostorViewMeta(pipeline_, batch_index, resources.meta_addr);
        }

        return InstanceBatchInternalAccess::SetBatchImpostorPBR(pipeline_, 
            batch_index,
            resources.channels[0], resources.channels[1],
            resources.channels[2], resources.channels[3],
            resources.channels[4], resources.meta_addr);
    }

    void ImpostorBillboardBatch::RetireResourceSet(SnapshotResourceSet &resources)
    {
        TextureManager *tm = graphics_ ? graphics_->GetTextureManager() : nullptr;
        BufferManager *bm = graphics_ ? graphics_->GetBufferManager() : nullptr;
        ::hgl::render::vulkan::Device *device = graphics_ ? graphics_->GetDevice() : nullptr;
        CredentialRetireBook *book = graphics_ ? graphics_->GetCredentialRetireBook() : nullptr;
        const bool quiesce_proven = device && device->IsQuiesceProven();
        auto retire = [&](TextureHandle &handle)
        {
            if (!handle.IsValid())
                return;
            if (quiesce_proven && tm)
            {
                if (!tm->RetireTextureAssetOnQuiesce(handle, true, "ImpostorBillboardBatch quiesced release"))
                    MLogWarningF(ECSImpostorBillboard, "Impostor Billboard 包装纹理句柄静默退休失败，将在管理器释放时清理");
            }
            else if (book)
            {
                if (!book->ParkTextureAsset(handle))
                    MLogWarningF(ECSImpostorBillboard, "Impostor Billboard 包装纹理句柄泊入凭据退休簿失败");
            }
            handle = TextureHandle();
        };
        retire(resources.shaded);
        for (uint32_t k = 0u; k < 5u; ++k)
            retire(resources.channels[k]);
        if (resources.meta_handle.IsValid())
        {
            if (bm)
                bm->ReleaseDeviceBuffer(resources.meta_handle);
            resources.meta_handle = BufferHandle();
        }
        resources.meta_addr = 0u;
        resources.pbr = false;
    }

    void ImpostorBillboardBatch::ReleaseResources()
    {
        if (pipeline_)
        {
            for (int v = 0; v < views_.GetCount(); ++v)
            {
                ViewSlot &slot = views_.GetData()[v];
                if (slot.batch_index == UINT32_MAX)
                    continue;
                InstanceBatchInternalAccess::SetBatchEnabled(pipeline_, slot.batch_index, false);
                InstanceBatchInternalAccess::SetBatchShadowReceive(pipeline_, slot.batch_index, false);
                InstanceBatchInternalAccess::SetBatchImpostorShadow(pipeline_, slot.batch_index, false);
                InstanceBatchInternalAccess::ClearBatchImpostorPBR(pipeline_, slot.batch_index);
                InstanceBatchInternalAccess::SetBatchCoverage(pipeline_, slot.batch_index, InstanceRenderPipeline::InstanceCoverageMode::Opaque);
                InstanceBatchInternalAccess::ClearBatchTextureArray(pipeline_, slot.batch_index);
                if (!InstanceBatchInternalAccess::DestroyBatch(pipeline_, slot.batch_index))
                    MLogWarningF(ECSImpostorBillboard, "Impostor Billboard 批次 %u 销毁失败", slot.batch_index);
                slot.batch_index = UINT32_MAX;
            }
        }
        DestroyShadowView();
        RetireResourceSet(resources_);
        views_.Clear();
        view_states_.Clear();
        instances_.Clear();
        snapshot_ = nullptr;
        capacity_ = 0u;
        bound_view_ = 0u;
        enabled_ = true;
    }

    void ImpostorBillboardBatch::DestroyShadowView()
    {
        for (uint32_t s = 0u; s < kShadowSlotCount; ++s)
        {
            ShadowSlot &slot = shadow_slots_[s];
            if (slot.view.batch_index != UINT32_MAX)
            {
                if (pipeline_)
                {
                    InstanceBatchInternalAccess::SetBatchEnabled(pipeline_, slot.view.batch_index, false);
                    InstanceBatchInternalAccess::SetBatchShadowProjectionOnly(pipeline_, slot.view.batch_index, false);
                    InstanceBatchInternalAccess::SetBatchImpostorShadow(pipeline_, slot.view.batch_index, false);
                    InstanceBatchInternalAccess::SetBatchCoverage(pipeline_, slot.view.batch_index, InstanceRenderPipeline::InstanceCoverageMode::Opaque);
                    InstanceBatchInternalAccess::ClearBatchTextureArray(pipeline_, slot.view.batch_index);
                    if (!InstanceBatchInternalAccess::DestroyBatch(pipeline_, slot.view.batch_index))
                        MLogWarningF(ECSImpostorBillboard, "Impostor Billboard 阴影批次 %u 销毁失败", slot.view.batch_index);
                }
            }
            slot.view = ViewSlot();
            slot.view.batch_index = UINT32_MAX;
            slot.states.Clear();
        }
        cast_shadow_ = false;
        active_shadow_slot_ = 0u;
    }

    bool ImpostorBillboardBatch::BindShadowResources(const uint32_t shadow_slot,
                                                      const SnapshotResourceSet &resources)
    {
        if (shadow_slot >= kShadowSlotCount)
            return false;
        ShadowSlot &slot = shadow_slots_[shadow_slot];
        if (slot.view.batch_index == UINT32_MAX)
            return false;
        const uint32_t batch_index = slot.view.batch_index;
        return InstanceBatchInternalAccess::SetBatchTextureArray(pipeline_, batch_index, resources.shaded)
            && InstanceBatchInternalAccess::SetBatchCoverage(pipeline_, batch_index, InstanceRenderPipeline::InstanceCoverageMode::AlphaTest)
            && InstanceBatchInternalAccess::SetBatchShadowReceive(pipeline_, batch_index, false)
            && InstanceBatchInternalAccess::SetBatchImpostorShadow(pipeline_, batch_index, true)
            && InstanceBatchInternalAccess::SetBatchShadowProjectionOnly(pipeline_, batch_index, true);
    }

    bool ImpostorBillboardBatch::EnsureShadowView(const uint32_t shadow_slot)
    {
        if (shadow_slot >= kShadowSlotCount)
            return false;
        ShadowSlot &slot = shadow_slots_[shadow_slot];
        if (slot.view.batch_index != UINT32_MAX)
            return true;
        if (!pipeline_ || views_.IsEmpty() || !resources_.shaded.IsValid())
            return false;
        AnsiString name("ImpostorShadow");
        if (!debug_name_.IsEmpty())
        {
            name = debug_name_ + ".Shadow";
            if (shadow_slot != 0u)
                name += AnsiString::numberOf(static_cast<int>(shadow_slot));
        }
        const uint32_t batch_index = InstanceBatchInternalAccess::CreateBatch(pipeline_, MakeBatchConfig(), capacity_, name.c_str(), false,
                                                            InstancePrimitiveType::Square);
        if (batch_index == UINT32_MAX)
            return false;
        auto fail_slot = [&]() -> bool
        {
            if (pipeline_ && slot.view.batch_index != UINT32_MAX)
            {
                InstanceBatchInternalAccess::SetBatchEnabled(pipeline_, slot.view.batch_index, false);
                InstanceBatchInternalAccess::SetBatchShadowProjectionOnly(pipeline_, slot.view.batch_index, false);
                InstanceBatchInternalAccess::SetBatchImpostorShadow(pipeline_, slot.view.batch_index, false);
                InstanceBatchInternalAccess::SetBatchCoverage(pipeline_, slot.view.batch_index, InstanceRenderPipeline::InstanceCoverageMode::Opaque);
                InstanceBatchInternalAccess::ClearBatchTextureArray(pipeline_, slot.view.batch_index);
                if (!InstanceBatchInternalAccess::DestroyBatch(pipeline_, slot.view.batch_index))
                    MLogWarningF(ECSImpostorBillboard, "Impostor Billboard 阴影批次 %u 销毁失败",
                                 slot.view.batch_index);
            }
            slot.view = ViewSlot();
            slot.view.batch_index = UINT32_MAX;
            slot.states.Clear();
            return false;
        };
        slot.view.batch_index = batch_index;
        if (!BindShadowResources(shadow_slot, resources_))
            return fail_slot();
        const int count = instances_.GetCount();
        ssbo::InstanceTransformRow hidden;
        hidden.scale[0] = hidden.scale[1] = hidden.scale[2] = 0.0f;
        for (int i = 0; i < count; ++i)
        {
            if (InstanceBatchInternalAccess::AddBatchInstance(pipeline_, batch_index, hidden) != static_cast<uint32_t>(i))
                return fail_slot();
        }
        slot.states.Resize(static_cast<int>(capacity_));
        for (int i = 0; i < static_cast<int>(capacity_); ++i)
        {
            slot.states.GetData()[i] = InstanceState();
            slot.states.GetData()[i].model_to_world = glm::mat4(1.0f);
        }
        // 阴影批次只由 shadow pass 消费，颜色 pass 因 shadow_projection_only 跳过。
        slot.view.has_camera = false;
        InstanceBatchInternalAccess::SetBatchEnabled(pipeline_, batch_index, false);
        return true;
    }

    ImpostorBillboardBatch::~ImpostorBillboardBatch()
    {
        ReleaseResources();
    }

    uint32_t ImpostorBillboardBatch::AddInstance(const glm::mat4 &model_to_world,
                                                 const ImpostorOutsidePolicy policy)
    {
        if (!IsValid())
        {
            last_reason_ = ImpostorStatusReason::ResourceNotReady;
            return UINT32_MAX;
        }
        const uint32_t index = GetInstanceCount();
        if (index >= capacity_)
        {
            last_reason_ = ImpostorStatusReason::OutOfMemory;
            return UINT32_MAX;
        }
        for (int v = 0; v < views_.GetCount(); ++v)
        {
            const scene::InstanceBatch *batch = InstanceBatchInternalAccess::GetBatch(pipeline_, views_.GetData()[v].batch_index);
            if (!batch || batch->GetInstanceCount() != index)
            {
                last_reason_ = ImpostorStatusReason::GpuFailed;
                return UINT32_MAX;
            }
        }

        ssbo::InstanceTransformRow hidden;
        hidden.scale[0] = hidden.scale[1] = hidden.scale[2] = 0.0f;
        for (int v = 0; v < views_.GetCount(); ++v)
        {
            const uint32_t pipeline_index = InstanceBatchInternalAccess::AddBatchInstance(pipeline_, views_.GetData()[v].batch_index, hidden);
            if (pipeline_index != index)
            {
                MLogErrorF(ECSImpostorBillboard, "Impostor Billboard 实例索引错位：view=%d pipeline=%u local=%u",
                           v, pipeline_index, index);
                last_reason_ = ImpostorStatusReason::GpuFailed;
                return UINT32_MAX;
            }
        }

        for (uint32_t s = 0u; s < kShadowSlotCount; ++s)
        {
            ShadowSlot &shadow_slot = shadow_slots_[s];
            if (shadow_slot.view.batch_index != UINT32_MAX
             && InstanceBatchInternalAccess::AddBatchInstance(pipeline_, shadow_slot.view.batch_index, hidden) != index)
            {
                MLogErrorF(ECSImpostorBillboard, "Impostor Billboard 阴影视图实例索引错位：pipeline=%u local=%u",
                           index, index);
                last_reason_ = ImpostorStatusReason::GpuFailed;
                return UINT32_MAX;
            }
        }

        InstanceDesc desc;
        desc.model_to_world = model_to_world;
        desc.outside_policy = policy;
        desc.crossfade_alpha = 1.0f;
        instances_.Add(desc);
        for (uint32_t s = 0u; s < kShadowSlotCount; ++s)
        {
            ShadowSlot &shadow_slot = shadow_slots_[s];
            if (shadow_slot.view.batch_index == UINT32_MAX)
                continue;
            if (shadow_slot.states.GetCount() <= static_cast<int>(index))
                shadow_slot.states.Resize(static_cast<int>(capacity_));
            shadow_slot.states.GetData()[index] = InstanceState();
            shadow_slot.states.GetData()[index].model_to_world = model_to_world;
        }
        const int view_count = views_.GetCount();
        for (int v = 0; v < view_count; ++v)
            InitDefaultState(view_states_.GetData()[v * static_cast<int>(capacity_) + static_cast<int>(index)],
                             model_to_world, policy);
        last_reason_ = ImpostorStatusReason::None;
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

    bool ImpostorBillboardBatch::SetInstanceEnabled(const uint32_t index, const bool enabled)
    {
        if (index >= GetInstanceCount())
            return false;
        InstanceDesc &desc = instances_.GetData()[index];
        if (desc.enabled == enabled)
            return true;
        desc.enabled = enabled;

        // 立即用已保存的观察相机重算行数据，避免切换帧残留可见 Billboard。
        bool all_updated = true;
        for (int v = 0; v < views_.GetCount(); ++v)
        {
            const ViewSlot &slot = views_.GetData()[v];
            if (slot.has_camera && !UpdateViewInternal(static_cast<uint32_t>(v), slot.camera))
                all_updated = false;
        }
        return all_updated;
    }

    bool ImpostorBillboardBatch::IsInstanceEnabled(const uint32_t index) const
    {
        if (index >= GetInstanceCount())
            return false;
        return instances_.GetData()[index].enabled;
    }

    bool ImpostorBillboardBatch::SetInstanceShadowEnabled(const uint32_t index, const bool enabled)
    {
        if (index >= GetInstanceCount())
            return false;
        instances_.GetData()[index].shadow_enabled = enabled;
        return true;
    }

    bool ImpostorBillboardBatch::IsInstanceShadowEnabled(const uint32_t index) const
    {
        if (index >= GetInstanceCount())
            return false;
        return instances_.GetData()[index].shadow_enabled;
    }

    const ImpostorBillboardBatch::InstanceState *ImpostorBillboardBatch::GetShadowInstanceState(
        const uint32_t shadow_slot, const uint32_t index) const
    {
        if (shadow_slot >= kShadowSlotCount)
            return nullptr;
        const ShadowSlot &slot = shadow_slots_[shadow_slot];
        if (index >= static_cast<uint32_t>(slot.states.GetCount()))
            return nullptr;
        return &slot.states.GetData()[index];
    }

    const ImpostorBillboardBatch::InstanceState *ImpostorBillboardBatch::GetShadowInstanceState(
        const uint32_t index) const
    {
        return GetShadowInstanceState(0u, index);
    }

    uint32_t ImpostorBillboardBatch::GetShadowBatchIndex(const uint32_t shadow_slot) const
    {
        if (shadow_slot >= kShadowSlotCount)
            return UINT32_MAX;
        return shadow_slots_[shadow_slot].view.batch_index;
    }

    uint32_t ImpostorBillboardBatch::GetShadowBatchIndex() const
    {
        return GetShadowBatchIndex(0u);
    }

    bool ImpostorBillboardBatch::SetShadowViewEnabled(const uint32_t shadow_slot, const bool enabled)
    {
        if (!pipeline_ || shadow_slot >= kShadowSlotCount)
            return false;
        const uint32_t batch_index = shadow_slots_[shadow_slot].view.batch_index;
        if (batch_index == UINT32_MAX)
            return false;
        InstanceBatchInternalAccess::SetBatchEnabled(pipeline_, batch_index, enabled);
        return true;
    }

    void ImpostorBillboardBatch::SetShadowViewEnabled(const bool enabled)
    {
        (void)SetShadowViewEnabled(0u, enabled);
    }

    bool ImpostorBillboardBatch::SetActiveShadowSlot(const uint32_t shadow_slot)
    {
        if (!cast_shadow_ || shadow_slot >= kShadowSlotCount)
            return false;
        if (!EnsureShadowView(shadow_slot))
            return false;
        active_shadow_slot_ = shadow_slot;
        for (uint32_t s = 0u; s < kShadowSlotCount; ++s)
        {
            const uint32_t batch_index = shadow_slots_[s].view.batch_index;
            if (batch_index != UINT32_MAX && pipeline_)
                InstanceBatchInternalAccess::SetBatchEnabled(pipeline_, batch_index, s == active_shadow_slot_);
        }
        return true;
    }

    bool ImpostorBillboardBatch::UpdateShadowForCamera(const uint32_t shadow_slot,
                                                       const ImpostorBillboardCamera &light_camera)
    {
        if (!GetCastShadow() || shadow_slot >= kShadowSlotCount)
            return false;
        if (!EnsureShadowView(shadow_slot))
        {
            last_reason_ = ImpostorStatusReason::GpuFailed;
            return false;
        }
        ShadowSlot &slot = shadow_slots_[shadow_slot];
        slot.view.camera = light_camera;
        slot.view.has_camera = true;
        bool all_rows_updated = true;
        ImpostorStatusReason first_instance_reason = ImpostorStatusReason::None;
        const int count = instances_.GetCount();
        for (int i = 0; i < count; ++i)
        {
            const InstanceDesc &desc = instances_.GetData()[i];
            InstanceState &state = slot.states.GetData()[i];
            state = InstanceState();
            state.model_to_world = desc.model_to_world;
            state.outside_policy = desc.outside_policy;
            state.reason = ImpostorStatusReason::None;
            ssbo::InstanceTransformRow row;
            bool drawn = false;
            if (desc.shadow_enabled)
            {
                ImpostorBillboardQuad quad;
                ImpostorStatusReason reason = ImpostorStatusReason::None;
                const bool built = BuildImpostorBillboardQuad(*snapshot_, desc.model_to_world,
                                                              light_camera, desc.outside_policy,
                                                              missing_policy_, missing_max_angle_deg_,
                                                              quad, &reason);
                state.quad = quad;
                state.reason = reason;
                if (built && quad.draw_billboard && ApplyImpostorBillboardRow(quad, row))
                {
                    // 阴影只投影完全不透明的选中视角；沿用颜色行 flags 的混合位会干扰，
                    // 因此清除混合标记与 crossfade 量化位（alpha = 1）。
                    row.flags = 0u;
                    drawn = true;
                }
                if (reason != ImpostorStatusReason::None
                 && first_instance_reason == ImpostorStatusReason::None)
                    first_instance_reason = reason;
            }
            if (!drawn)
            {
                row.position[0] = state.quad.world_center.x;
                row.position[1] = state.quad.world_center.y;
                row.position[2] = state.quad.world_center.z;
                row.scale[0] = row.scale[1] = row.scale[2] = 0.0f;
            }
            state.fallback_to_model = !drawn;
            if (!InstanceBatchInternalAccess::SetBatchInstance(pipeline_, slot.view.batch_index, static_cast<uint32_t>(i), row))
                all_rows_updated = false;
        }
        last_reason_ = first_instance_reason;
        return all_rows_updated;
    }

    bool ImpostorBillboardBatch::UpdateShadowForCamera(const ImpostorBillboardCamera &light_camera)
    {
        return UpdateShadowForCamera(0u, light_camera);
    }

    bool ImpostorBillboardBatch::RefreshCoverageMode()
    {
        if (!pipeline_)
            return false;
        bool any_crossfade = false;
        for (int i = 0; i < instances_.GetCount(); ++i)
            if (instances_.GetData()[i].crossfade_alpha < 0.9999f)
            { any_crossfade = true; break; }
        const auto mode = any_crossfade
            ? InstanceRenderPipeline::InstanceCoverageMode::Dither
            : InstanceRenderPipeline::InstanceCoverageMode::AlphaTest;
        bool ok = true;
        for (int v = 0; v < views_.GetCount(); ++v)
        {
            const uint32_t batch_index = views_.GetData()[v].batch_index;
            if (batch_index != UINT32_MAX
             && !InstanceBatchInternalAccess::SetBatchCoverage(pipeline_, batch_index, mode))
                ok = false;
        }
        return ok;
    }

    bool ImpostorBillboardBatch::SetInstanceCrossfadeAlpha(const uint32_t index, const float alpha)
    {
        if (index >= static_cast<uint32_t>(instances_.GetCount()) || !std::isfinite(alpha))
            return false;
        const float clamped = glm::clamp(alpha, 0.0f, 1.0f);
        InstanceDesc &desc = instances_.GetData()[index];
        if (desc.crossfade_alpha == clamped)
            return true;
        desc.crossfade_alpha = clamped;
        bool ok = RefreshCoverageMode();
        for (int v = 0; v < views_.GetCount(); ++v)
        {
            const ViewSlot &slot = views_.GetData()[v];
            if (slot.has_camera && !UpdateViewInternal(static_cast<uint32_t>(v), slot.camera))
                ok = false;
        }
        return ok;
    }

    float ImpostorBillboardBatch::GetInstanceCrossfadeAlpha(const uint32_t index) const
    {
        if (index >= static_cast<uint32_t>(instances_.GetCount()))
            return 0.0f;
        return instances_.GetData()[index].crossfade_alpha;
    }

    void ImpostorBillboardBatch::ResetViewRows(const uint32_t view_index)
    {
        if (view_index >= static_cast<uint32_t>(views_.GetCount()))
            return;
        const ViewSlot &slot = views_.GetData()[view_index];
        const int count = instances_.GetCount();
        for (int i = 0; i < count; ++i)
        {
            const InstanceDesc &desc = instances_.GetData()[i];
            InstanceState &state = view_states_.GetData()[static_cast<int>(view_index * capacity_) + i];
            InitDefaultState(state, desc.model_to_world, desc.outside_policy);
            const ssbo::InstanceTransformRow row = MakeHiddenRow(state);
            if (!InstanceBatchInternalAccess::SetBatchInstance(pipeline_, slot.batch_index, static_cast<uint32_t>(i), row))
                MLogWarningF(ECSImpostorBillboard, "Impostor Billboard 重置视图隐藏行失败：view=%u instance=%d",
                             view_index, i);
        }
    }

    bool ImpostorBillboardBatch::UpdateViewInternal(const uint32_t view_index,
                                                    const ImpostorBillboardCamera &camera)
    {
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), view_index, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementUpdate), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementUpdate, profile_context);

        if (!IsValid() || view_index >= static_cast<uint32_t>(views_.GetCount()))
        {
            last_reason_ = ImpostorStatusReason::ResourceNotReady;
            return false;
        }
        ViewSlot &slot = views_.GetData()[view_index];
        slot.camera = camera;
        slot.has_camera = true;

        bool all_rows_updated = true;
        ImpostorStatusReason first_instance_reason = ImpostorStatusReason::None;
        const int count = instances_.GetCount();
        uint64 billboard_draw_count = 0;
        for (int i = 0; i < count; ++i)
        {
            const InstanceDesc &desc = instances_.GetData()[i];
            InstanceState &state = view_states_.GetData()[static_cast<int>(view_index * capacity_) + i];
            state.model_to_world = desc.model_to_world;
            state.outside_policy = desc.outside_policy;

            ImpostorBillboardQuad quad;
            ImpostorStatusReason reason = ImpostorStatusReason::None;
            const bool built = BuildImpostorBillboardQuad(*snapshot_, desc.model_to_world,
                                                          camera, desc.outside_policy,
                                                          missing_policy_, missing_max_angle_deg_,
                                                          quad, &reason);
            state.quad = quad;
            state.reason = reason;
            state.fallback_to_model = !built || !quad.draw_billboard || !desc.enabled;
            if (first_instance_reason == ImpostorStatusReason::None
             && reason != ImpostorStatusReason::None)
                first_instance_reason = reason;

            ssbo::InstanceTransformRow row;
            if (built && quad.draw_billboard && desc.enabled && ApplyImpostorBillboardRow(quad, row))
            {
                const uint32_t quantized = desc.crossfade_alpha < 0.9999f
                    ? static_cast<uint32_t>(glm::clamp(std::lround(desc.crossfade_alpha * 511.0f), 1l, 511l))
                    : 0u;
                row.flags = (row.flags & ~(0x1FFu << 22u)) | (quantized << 22u);
                if (!InstanceBatchInternalAccess::SetBatchInstance(pipeline_, slot.batch_index, static_cast<uint32_t>(i), row))
                    all_rows_updated = false;
                else
                    ++billboard_draw_count;
            }
            else
            {
                row = ssbo::InstanceTransformRow();
                const glm::vec3 fallback_center = built
                    ? quad.world_center
                    : glm::vec3(desc.model_to_world * glm::vec4(
                        (snapshot_->bounds.min + snapshot_->bounds.max) * 0.5f, 1.0f));
                row.position[0] = fallback_center.x;
                row.position[1] = fallback_center.y;
                row.position[2] = fallback_center.z;
                row.scale[0] = row.scale[1] = row.scale[2] = 0.0f;
                row.texture_layer = 0u;
                if (!InstanceBatchInternalAccess::SetBatchInstance(pipeline_, slot.batch_index, static_cast<uint32_t>(i), row))
                    all_rows_updated = false;
            }
        }
        last_reason_ = first_instance_reason;
        if (profile_runtime)
        {
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkItems,
                                           static_cast<uint64>(count),
                                           reinterpret_cast<uint64_t>(this));
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           billboard_draw_count,
                                           reinterpret_cast<uint64_t>(this));
        }
        return all_rows_updated;
    }

    bool ImpostorBillboardBatch::UpdateForCamera(const ImpostorBillboardCamera &camera)
    {
        return UpdateViewInternal(0u, camera);
    }

    bool ImpostorBillboardBatch::UpdateView(const uint32_t view_index, const ImpostorBillboardCamera &camera)
    {
        return UpdateViewInternal(view_index, camera);
    }

    uint32_t ImpostorBillboardBatch::CreateView(const ImpostorBillboardCamera &camera, const char *debug_name)
    {
        if (!IsValid())
        {
            last_reason_ = ImpostorStatusReason::ResourceNotReady;
            return UINT32_MAX;
        }

        AnsiString name = (debug_name && debug_name[0] != '\0')
            ? AnsiString(debug_name)
            : AnsiString("ImpostorView") + AnsiString::numberOf(static_cast<int>(views_.GetCount()));
        const uint32_t batch_index = InstanceBatchInternalAccess::CreateBatch(pipeline_, MakeBatchConfig(), capacity_, name.c_str(), false,
                                                            InstancePrimitiveType::Square);
        if (batch_index == UINT32_MAX)
        {
            last_reason_ = ImpostorStatusReason::GpuFailed;
            return UINT32_MAX;
        }
        if (!ApplyResourceSetToBatch(batch_index, resources_))
        {
            InstanceBatchInternalAccess::DestroyBatch(pipeline_, batch_index);
            last_reason_ = ImpostorStatusReason::GpuFailed;
            return UINT32_MAX;
        }

        const int count = instances_.GetCount();
        ssbo::InstanceTransformRow hidden;
        hidden.scale[0] = hidden.scale[1] = hidden.scale[2] = 0.0f;
        for (int i = 0; i < count; ++i)
        {
            const uint32_t added = InstanceBatchInternalAccess::AddBatchInstance(pipeline_, batch_index, hidden);
            if (added != static_cast<uint32_t>(i))
            {
                InstanceBatchInternalAccess::DestroyBatch(pipeline_, batch_index);
                last_reason_ = ImpostorStatusReason::GpuFailed;
                return UINT32_MAX;
            }
        }

        ViewSlot slot;
        slot.batch_index = batch_index;
        slot.camera = camera;
        slot.has_camera = false;
        slot.enabled = true;
        views_.Add(slot);
        const uint32_t view_index = static_cast<uint32_t>(views_.GetCount() - 1);
        view_states_.Resize(static_cast<int>(view_index + 1u) * static_cast<int>(capacity_));
        for (int i = 0; i < count; ++i)
        {
            const InstanceDesc &desc = instances_.GetData()[i];
            InitDefaultState(view_states_.GetData()[static_cast<int>(view_index * capacity_) + i],
                             desc.model_to_world, desc.outside_policy);
        }
        if (!UpdateViewInternal(view_index, camera))
        {
            last_reason_ = ImpostorStatusReason::GpuFailed;
            return UINT32_MAX;
        }
        last_reason_ = ImpostorStatusReason::None;
        return view_index;
    }

    bool ImpostorBillboardBatch::BindView(const uint32_t view_index)
    {
        if (view_index >= static_cast<uint32_t>(views_.GetCount()) || !IsValid())
        {
            last_reason_ = ImpostorStatusReason::InvalidSpec;
            return false;
        }
        bound_view_ = view_index;
        for (int v = 0; v < views_.GetCount(); ++v)
        {
            const ViewSlot &slot = views_.GetData()[v];
            InstanceBatchInternalAccess::SetBatchEnabled(pipeline_, slot.batch_index, enabled_ && static_cast<uint32_t>(v) == bound_view_);
        }
        last_reason_ = ImpostorStatusReason::None;
        return true;
    }

    bool ImpostorBillboardBatch::SetSnapshot(SharedPtr<ImpostorSnapshot> snapshot,
                                             ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        if (snapshot == snapshot_)
        {
            const bool valid = IsValid();
            if (out_reason) *out_reason = valid ? ImpostorStatusReason::None : last_reason_;
            return valid;
        }
        if (!pipeline_ || !graphics_ || views_.IsEmpty() || capacity_ == 0u)
        {
            last_reason_ = ImpostorStatusReason::ResourceNotReady;
            if (out_reason) *out_reason = last_reason_;
            return false;
        }

        SnapshotResourceSet new_resources;
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        if (!AcquireSnapshotResources(snapshot, new_resources, &reason))
        {
            last_reason_ = reason;
            if (out_reason) *out_reason = reason;
            return false;
        }

        bool applied = true;
        for (int v = 0; v < views_.GetCount(); ++v)
        {
            if (!ApplyResourceSetToBatch(views_.GetData()[v].batch_index, new_resources))
            {
                applied = false;
                break;
            }
        }
        if (applied)
        {
            for (uint32_t s = 0u; s < kShadowSlotCount; ++s)
            {
                if (shadow_slots_[s].view.batch_index != UINT32_MAX
                 && !BindShadowResources(s, new_resources))
                {
                    applied = false;
                    break;
                }
            }
        }
        if (!applied)
        {
            for (int v = 0; v < views_.GetCount(); ++v)
                ApplyResourceSetToBatch(views_.GetData()[v].batch_index, resources_);
            for (uint32_t s = 0u; s < kShadowSlotCount; ++s)
                if (shadow_slots_[s].view.batch_index != UINT32_MAX)
                    BindShadowResources(s, resources_);
            RetireResourceSet(new_resources);
            last_reason_ = ImpostorStatusReason::GpuFailed;
            if (out_reason) *out_reason = last_reason_;
            return false;
        }

        SnapshotResourceSet old_resources = resources_;
        resources_ = new_resources;
        snapshot_ = snapshot;
        RetireResourceSet(old_resources);
        last_reason_ = ImpostorStatusReason::None;
        if (!RefreshCoverageMode())
        {
            last_reason_ = ImpostorStatusReason::GpuFailed;
            if (out_reason) *out_reason = last_reason_;
            return false;
        }

        for (int v = 0; v < views_.GetCount(); ++v)
        {
            const uint32_t view_index = static_cast<uint32_t>(v);
            const bool has_camera = views_.GetData()[v].has_camera;
            const ImpostorBillboardCamera camera = views_.GetData()[v].camera;
            ResetViewRows(view_index);
            if (has_camera)
            {
                if (!UpdateViewInternal(view_index, camera))
                {
                    last_reason_ = ImpostorStatusReason::GpuFailed;
                    if (out_reason) *out_reason = last_reason_;
                    return false;
                }
            }
            else
            {
                views_.GetData()[v].has_camera = false;
            }
        }
        for (uint32_t s = 0u; s < kShadowSlotCount; ++s)
        {
            ShadowSlot &shadow = shadow_slots_[s];
            if (shadow.view.batch_index == UINT32_MAX)
                continue;
            const bool had_shadow_camera = shadow.view.has_camera;
            const ImpostorBillboardCamera shadow_camera = shadow.view.camera;
            ssbo::InstanceTransformRow hidden;
            hidden.scale[0] = hidden.scale[1] = hidden.scale[2] = 0.0f;
            const int count = instances_.GetCount();
            for (int i = 0; i < count; ++i)
            {
                if (!InstanceBatchInternalAccess::SetBatchInstance(pipeline_, shadow.view.batch_index, static_cast<uint32_t>(i), hidden))
                    last_reason_ = ImpostorStatusReason::GpuFailed;
                shadow.states.GetData()[i] = InstanceState();
                shadow.states.GetData()[i].model_to_world = instances_.GetData()[i].model_to_world;
            }
            shadow.view.has_camera = false;
            if (had_shadow_camera && GetCastShadow())
                UpdateShadowForCamera(s, shadow_camera);
        }
        if (out_reason) *out_reason = last_reason_;
        return true;
    }

    void ImpostorBillboardBatch::SetEnabled(const bool enabled)
    {
        enabled_ = enabled;
        if (!pipeline_)
            return;
        for (int v = 0; v < views_.GetCount(); ++v)
        {
            const ViewSlot &slot = views_.GetData()[v];
            InstanceBatchInternalAccess::SetBatchEnabled(pipeline_, slot.batch_index, enabled_ && static_cast<uint32_t>(v) == bound_view_);
        }
    }

    bool ImpostorBillboardBatch::SetCastShadow(const bool enabled)
    {
        if (!pipeline_ || views_.IsEmpty())
            return !enabled;
        if (!enabled)
        {
            cast_shadow_ = false;
            for (uint32_t s = 0u; s < kShadowSlotCount; ++s)
            {
                const uint32_t batch_index = shadow_slots_[s].view.batch_index;
                if (batch_index != UINT32_MAX)
                {
                    InstanceBatchInternalAccess::SetBatchEnabled(pipeline_, batch_index, false);
                    InstanceBatchInternalAccess::SetBatchImpostorShadow(pipeline_, batch_index, false);
                }
            }
            last_reason_ = ImpostorStatusReason::None;
            return true;
        }
        if (active_shadow_slot_ >= kShadowSlotCount)
            active_shadow_slot_ = 0u;
        if (!EnsureShadowView(active_shadow_slot_))
            return false;
        if (!BindShadowResources(active_shadow_slot_, resources_))
            return false;
        cast_shadow_ = true;
        if (!SetActiveShadowSlot(active_shadow_slot_))
            return false;
        last_reason_ = ImpostorStatusReason::None;
        return true;
    }

    bool ImpostorBillboardBatch::GetCastShadow() const
    {
        if (!pipeline_ || !cast_shadow_ || active_shadow_slot_ >= kShadowSlotCount)
            return false;
        const uint32_t batch_index = shadow_slots_[active_shadow_slot_].view.batch_index;
        if (batch_index == UINT32_MAX)
            return false;
        return InstanceBatchInternalAccess::GetBatchImpostorShadow(pipeline_, batch_index);
    }

    void ImpostorBillboardBatch::SetMissingViewPolicy(const ImpostorMissingViewPolicy policy,
                                                      const float max_angle_deg)
    {
        missing_policy_ = policy;
        missing_max_angle_deg_ = max_angle_deg;
    }

    bool CollectImpostorCaptureProxies(ECSContext *world,
                                       const EntityID *entities,
                                       const uint32_t entity_count,
                                       ManagedArray<scene::impostor::ImpostorCaptureProxy> &out_proxies)
    {
        out_proxies.Clear();
        if (!world || !entities || entity_count == 0u)
            return false;
        for (uint32_t i = 0u; i < entity_count; ++i)
        {
            const EntityID eid = entities[i];
            if (!eid.IsValid() || !world->GetEntity(eid))
                continue;
            const GeometryData *gd = world->GetGeometryData(eid);
            if (!gd)
                continue;
            const mtl::MaterialRecipe *recipe = gd->GetAssetMaterialRecipe();
            if (!recipe)
                continue;
            scene::impostor::ImpostorCaptureProxy captured;
            if (!gd->AcquirePrimitiveAssetShare(captured.primitive_share))
                continue;
            captured.primitive_handle = captured.primitive_share.GetHandle();
            auto *registry = world->Environment().GetGraphicsContext()
                ? world->Environment().GetGraphicsContext()->GetPrimitiveAssetRegistry() : nullptr;
            const auto asset_view = registry
                ? registry->BorrowPrimitiveForShare(captured.primitive_handle, captured.primitive_share)
                : scene::PrimitiveAssetRegistry::PrimitiveBorrow();
            const scene::PrimitiveAsset *asset = asset_view.Get();
            scene::Geometry *geo = asset ? asset->GetGeometry() : nullptr;
            if (!geo)
                continue;
            captured.geometry = geo;
            captured.recipe = *recipe;
            if (const MaterialData *material_data = world->RenderData().GetMaterialData(eid))
                if (const scene::GlobalSSBOBinding *binding = material_data->GetDataResourceBinding())
                    captured.material_binding = *binding;
            captured.source_identity = AnsiString::numberOf(static_cast<int64_t>(captured.primitive_handle.low))
                + ":" + AnsiString::numberOf(static_cast<int64_t>(captured.primitive_handle.high));
            const TransformAccessor ta = world->Spatial().GetTransformByEntity(eid);
            captured.world_matrix = ta.IsValid() ? ta.GetWorldMatrix() : glm::mat4(1.0f);
            scene::impostor::ImpostorCaptureProxy *proxy = out_proxies.Create();
            *proxy = static_cast<scene::impostor::ImpostorCaptureProxy &&>(captured);
        }
        return out_proxies.GetCount() > 0;
    }

    const ImpostorBillboardBatch::InstanceState *ImpostorBillboardBatch::GetInstanceState(const uint32_t index) const
    {
        return GetViewInstanceState(0u, index);
    }

    const ImpostorBillboardBatch::InstanceState *ImpostorBillboardBatch::GetViewInstanceState(
        const uint32_t view_index, const uint32_t instance_index) const
    {
        if (view_index >= static_cast<uint32_t>(views_.GetCount()) || instance_index >= GetInstanceCount())
            return nullptr;
        return &view_states_.GetData()[static_cast<int>(view_index * capacity_) + static_cast<int>(instance_index)];
    }
}
