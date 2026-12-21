#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/storage/CameraInfoStorage.h>
#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/support/cull/GPUCullSystem.h>
#include <hgl/scene/render/RenderContext.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/EnvironmentManager.h>
#include <hgl/scene/ubo/WorldAddresses.h>
#include <hgl/scene/ssbo/MeshletWorkItem.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/buffer/StructView.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/log/Log.h>
#include <cstring>
#include <cstdio>
#include <vector>



namespace hgl::ecs
{
        uint64_t ECSContext::ResolveTransformDeviceAddress() const
        {
            if (auto ts = GetSystem<TransformSystem>())
                if (auto *tb = ts->GetTransformBuffer())
                    if (auto *l2w_buf = tb->GetTransformDataBuffer())
                        if (auto *l2w_gpu = l2w_buf->GetGPUBuffer())
                            if (auto *device = render_environment.GetGPUDevice())
                                return device->GetBufferDeviceAddressAligned16(l2w_gpu->GetVkDeviceBuffer());
            return 0;
        }

        uint64_t ECSContext::ResolveModelExpansionAddress() const
        {
            if (auto cull = GetSystem<GPUCullSystem>())
                return cull->GetModelExpansionArenaAddress();
            return 0;
        }

        uint64_t ECSContext::ResolveMeshletWorkItemAddress() const
        {
            if (auto cull = GetSystem<GPUCullSystem>())
            {
                const uint64_t base = cull->GetMeshletWorkItemAddress();
                if (!base)
                    return 0;
                const uint32_t slot = 0u;
                return base + uint64_t(slot)
                    * uint64_t(GPUCullSystem::kMeshletWorkItemCapacity)
                    * sizeof(scene::ssbo::MeshletWorkItem);
            }
            return 0;
        }

        uint64_t ECSContext::ResolveMeshletWorkItemCountAddress() const
        {
            if (auto cull = GetSystem<GPUCullSystem>())
            {
                const uint64_t base = cull->GetMeshletWorkItemCountAddress();
                if (!base)
                    return 0;
                const uint32_t slot = 0u;
                return base + uint64_t(slot)
                    * uint64_t(GPUCullSystem::kMeshletWorkItemCountSlotBytes);
            }
            return 0;
        }

        bool ECSContext::SyncGPUResourceAddresses()
        {
            uint64_t hzb_depth_address = 0;
            uint32_t hzb_width = 0;
            uint32_t hzb_height = 0;
            uint32_t hzb_mip_count = 0;
            uint64_t cull_diagnostic_address = 0;
            uint32_t cull_diagnostic_capacity = 0;
            uint64_t bone_offset_out_address = 0;
            if (auto cull = GetSystem<GPUCullSystem>())
            {
                hzb_depth_address = cull->GetHZBDepthAddress();
                hzb_width = cull->GetHZBWidth();
                hzb_height = cull->GetHZBHeight();
                hzb_mip_count = cull->GetHZBMipCount();
                cull_diagnostic_address = cull->GetCullDiagnosticAddress();
                cull_diagnostic_capacity = cull->GetCullDiagnosticRecordCapacity();
                bone_offset_out_address = cull->GetBoneOffsetOutAddress();
            }

            return gpu_resources.SyncWorldAddresses(
                ResolveTransformDeviceAddress(),
                ResolveModelExpansionAddress(), ResolveMeshletWorkItemAddress(),
                ResolveMeshletWorkItemCountAddress(),
                hzb_depth_address, hzb_width, hzb_height, hzb_mip_count,
                cull_diagnostic_address, cull_diagnostic_capacity,
                bone_offset_out_address);
        }

        void ECSContext::SetEnvProfileID(::hgl::render::EnvProfileID id, bool take_ownership)
        {
            render_environment.SetEnvProfileID(id, take_ownership);
            SyncGPUResourceAddresses();
        }

        ::hgl::render::EnvProfileID ECSContext::CreateEnvProfile(const AnsiString &name,
                                                         const scene::EnvironmentInfo &init)
        {
            const ::hgl::render::EnvProfileID id = render_environment.CreateEnvProfile(name, init);
            if (id != ::hgl::render::kEnvProfileInvalid)
                SyncGPUResourceAddresses();
            return id;
        }

} // namespace hgl::ecs
