#include<hgl/scene/particle/ParticleSimulation.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/pipeline/VKComputePipeline.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<cmath>
#include<cstring>

namespace hgl::scene::particle
{
    namespace
    {
        inline bool IsValidStep(const float dt)
        {
            return std::isfinite(dt) && dt > 0.0f && dt <= 0.25f;
        }

        ::hgl::render::vulkan::Buffer *CreateParticleBuffer(::hgl::render::vulkan::Device *device, const char *name,
                                         const VkBufferUsageFlags usage,
                                         const VkDeviceSize bytes, const void *data)
        {
            return device->CreateBuffer(::hgl::render::vulkan::ObjectNameBuilder(name), usage, bytes, bytes, data,
                                        ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible, ::hgl::render::vulkan::SharingMode::Exclusive);
        }
    }

    GPUParticleSimulation::~GPUParticleSimulation()
    {
        Shutdown();
    }

    bool GPUParticleSimulation::Initialize(scene::GraphicsContext *graphics, const uint32_t capacity,
                                           const uint32_t groups_x)
    {
        if (initialized_)
            return true;
        if (!graphics || capacity == 0u || groups_x == 0u)
            return false;

        graphics_ = graphics;
        device_ = graphics->GetDevice();
        shader_manager_ = graphics->GetMaterialManager();
        if (!device_ || !shader_manager_)
            return false;

        capacity_ = capacity;
        groups_x_ = groups_x;

        const VkBufferUsageFlags storage_usage =
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
            | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

        const ParticleSimulationControl zero_control{};
        state_a_ = CreateParticleBuffer(device_, "Particle.Simulation.StateA", storage_usage,
                                        static_cast<VkDeviceSize>(capacity_) * sizeof(ParticleState), nullptr);
        state_b_ = CreateParticleBuffer(device_, "Particle.Simulation.StateB", storage_usage,
                                        static_cast<VkDeviceSize>(capacity_) * sizeof(ParticleState), nullptr);
        control_ = CreateParticleBuffer(device_, "Particle.Simulation.Control", storage_usage,
                                        sizeof(ParticleSimulationControl), &zero_control);
        const uint32_t zero_indirect[3] = { groups_x_, 0u, 1u };
        indirect_ = CreateParticleBuffer(device_, "Particle.Simulation.Indirect",
                                         storage_usage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                                         16u, zero_indirect);
        modules_ = CreateParticleBuffer(device_, "Particle.Simulation.Modules", storage_usage,
                                        static_cast<VkDeviceSize>(module_capacity_) * sizeof(ParticleModuleDesc), nullptr);

        compute_cmd_ = device_->CreateComputeCommandBuffer("ParticleSimulation");
        compute_queue_ = device_->CreateQueue("ParticleSimulation", 1u);
        if (!state_a_ || !state_b_ || !control_ || !indirect_ || !modules_ || !compute_cmd_ || !compute_queue_)
        {
            MLogErrorF(SceneParticle,"[GPUParticleSimulation] 创建 GPU 模拟资源失败");
            Shutdown();
            return false;
        }

        const AnsiString spawn_src = ::hgl::scene::assets::LoadShaderLibrarySourceText("compute/particle_spawn.glsl");
        const AnsiString update_src = ::hgl::scene::assets::LoadShaderLibrarySourceText("compute/particle_update.glsl");
        const AnsiString compact_src = ::hgl::scene::assets::LoadShaderLibrarySourceText("compute/particle_compact.glsl");
        if (spawn_src.IsEmpty() || update_src.IsEmpty() || compact_src.IsEmpty())
        {
            MLogErrorF(SceneParticle,"[GPUParticleSimulation] 无法加载粒子 compute shader 源码");
            Shutdown();
            return false;
        }

        constexpr uint32_t kLegacyPushSize =
            static_cast<uint32_t>(offsetof(ParticleSimulationPush, spawn_position));
        spawn_pipeline_ = shader_manager_->CreateComputePipeline(
            "ParticleSimulation.Spawn", spawn_src, sizeof(ParticleSimulationPush));
        update_pipeline_ = shader_manager_->CreateComputePipeline(
            "ParticleSimulation.Update", update_src, kLegacyPushSize);
        compact_pipeline_ = shader_manager_->CreateComputePipeline(
            "ParticleSimulation.Compact", compact_src, kLegacyPushSize);
        if (!spawn_pipeline_ || !update_pipeline_ || !compact_pipeline_)
        {
            MLogErrorF(SceneParticle,"[GPUParticleSimulation] 创建粒子 compute pipeline 失败");
            Shutdown();
            return false;
        }

        initialized_ = true;
        return true;
    }

    bool GPUParticleSimulation::Step(const float dt, const uint32_t spawn_count,
                                     const uint32_t spawn_step_id, const ParticleModulePlan &plan,
                                     const ParticleSpawnParams &spawn_params)
    {
        if (!SubmitSteps(dt, &spawn_count, 1u, spawn_step_id, plan, spawn_params))
            return false;
        return WaitLastSubmit();
    }

    bool GPUParticleSimulation::SubmitSteps(const float dt, const uint32_t *spawn_counts,
                                            const uint32_t step_count, const uint32_t first_step_id,
                                            const ParticleModulePlan &plan,
                                            const ParticleSpawnParams &spawn_params)
    {
        if (!initialized_ || !IsValidStep(dt) || !spawn_counts || step_count == 0u)
            return false;
        if (first_step_id > UINT32_MAX - step_count)
            return false;
        if (!ValidateParticleSpawnParams(spawn_params))
        {
            MLogErrorF(SceneParticle,"[GPUParticleSimulation] 出生参数无效");
            return false;
        }
        if (pending_submission_ && !IsLastSubmitComplete())
        {
            MLogErrorF(SceneParticle,"[GPUParticleSimulation] 上一提交尚未完成，拒绝复用命令缓冲");
            return false;
        }
        pending_submission_ = false;
        if (plan.GetCount() > module_capacity_)
        {
            MLogErrorF(SceneParticle,"[GPUParticleSimulation] 模块数 {} 超过容量 {}", plan.GetCount(), module_capacity_);
            return false;
        }
        uint32_t bad_index = UINT32_MAX;
        if (!ValidateComputeParticlePlan(plan, bad_index))
        {
            MLogErrorF(SceneParticle,"[GPUParticleSimulation] 计划无效或含未支持模块 index={}", bad_index);
            return false;
        }

        if (plan.GetCount() > 0u
         && !modules_->Write(plan.modules.GetData(), 0u,
                             static_cast<uint32_t>(plan.GetCount() * sizeof(ParticleModuleDesc))))
        {
            MLogErrorF(SceneParticle,"[GPUParticleSimulation] 上传模块计划失败");
            return false;
        }

        ParticleSimulationPush pc{};
        pc.state_a_addr = device_->GetBufferDeviceAddressAligned16(state_a_->GetBuffer());
        pc.state_b_addr = device_->GetBufferDeviceAddressAligned16(state_b_->GetBuffer());
        pc.control_addr = device_->GetBufferDeviceAddressAligned16(control_->GetBuffer());
        pc.indirect_addr = device_->GetBufferDeviceAddressAligned16(indirect_->GetBuffer());
        pc.module_addr = device_->GetBufferDeviceAddressAligned16(modules_->GetBuffer());
        pc.capacity = capacity_;
        pc.module_count = plan.GetCount();
        pc.groups_x = groups_x_;
        pc.dt = dt;
        pc.spawn_position[0] = spawn_params.position[0];
        pc.spawn_position[1] = spawn_params.position[1];
        pc.spawn_position[2] = spawn_params.position[2];
        pc.spawn_spread = spawn_params.position_spread;
        pc.spawn_velocity[0] = spawn_params.velocity[0];
        pc.spawn_velocity[1] = spawn_params.velocity[1];
        pc.spawn_velocity[2] = spawn_params.velocity[2];
        pc.spawn_velocity_spread = spawn_params.velocity_spread;
        pc.spawn_seed = spawn_params.seed;
        if (pc.state_a_addr == 0u || pc.state_b_addr == 0u || pc.control_addr == 0u
         || pc.indirect_addr == 0u || pc.module_addr == 0u)
        {
            MLogErrorF(SceneParticle,"[GPUParticleSimulation] 粒子模拟缓冲 BDA 无效");
            return false;
        }

        if (!compute_cmd_->Begin())
            return false;

        const VkBuffer state_a_vk = state_a_->GetBuffer();
        const VkBuffer state_b_vk = state_b_->GetBuffer();
        const VkBuffer control_vk = control_->GetBuffer();
        const VkBuffer indirect_vk = indirect_->GetBuffer();
        constexpr uint32_t kLegacyPushSize =
            static_cast<uint32_t>(offsetof(ParticleSimulationPush, spawn_position));

        // 上一次提交（compute compact）与上一帧图形消费者都可能访问这些缓冲：
        // 先建立跨提交/跨阶段依赖，再开始本轮固定步。
        compute_cmd_->BufferMemoryBarrier2(state_a_vk,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        compute_cmd_->BufferMemoryBarrier2(state_b_vk,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_READ_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);
        compute_cmd_->BufferMemoryBarrier2(control_vk,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_WRITE_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        compute_cmd_->BufferMemoryBarrier2(indirect_vk,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

        for (uint32_t step_index = 0u; step_index < step_count; ++step_index)
        {
            const uint32_t spawn_count = spawn_counts[step_index];
            const bool final_step = (step_index + 1u == step_count);
            ParticleSimulationPush step_pc = pc;
            step_pc.spawn_count = spawn_count;
            step_pc.spawn_step_id = first_step_id + step_index;

            if (spawn_count > 0u)
            {
                auto *p = spawn_pipeline_;
                compute_cmd_->BindPipeline(p);
                graphics_->BindGlobalDescriptorSets(compute_cmd_, p->GetPipelineLayout());
                compute_cmd_->PushConstants(p->GetPipelineLayout(), &step_pc, sizeof(step_pc));
                compute_cmd_->Dispatch(1u, 1u, 1u); // deterministic serial Spawn pass

                compute_cmd_->BufferMemoryBarrier2(state_a_vk,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
                compute_cmd_->BufferMemoryBarrier2(control_vk,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
            }

            {
                auto *p = update_pipeline_;
                compute_cmd_->BindPipeline(p);
                graphics_->BindGlobalDescriptorSets(compute_cmd_, p->GetPipelineLayout());
                compute_cmd_->PushConstants(p->GetPipelineLayout(), &step_pc, kLegacyPushSize);
                compute_cmd_->Dispatch((capacity_ + 63u) / 64u, 1u, 1u);
                compute_cmd_->BufferMemoryBarrier2(state_b_vk,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
                compute_cmd_->BufferMemoryBarrier2(control_vk,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
            }

            {
                auto *p = compact_pipeline_;
                compute_cmd_->BindPipeline(p);
                graphics_->BindGlobalDescriptorSets(compute_cmd_, p->GetPipelineLayout());
                compute_cmd_->PushConstants(p->GetPipelineLayout(), &step_pc, kLegacyPushSize);
                compute_cmd_->Dispatch(1u, 1u, 1u);

                if (!final_step)
                {
                    compute_cmd_->BufferMemoryBarrier2(state_a_vk,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
                    compute_cmd_->BufferMemoryBarrier2(state_b_vk,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);
                    compute_cmd_->BufferMemoryBarrier2(control_vk,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
                    compute_cmd_->BufferMemoryBarrier2(indirect_vk,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);
                }
                else
                {
                    // Compact 结果除诊断读回外，也直接供后续 mesh shader / 间接绘制消费。
                    compute_cmd_->BufferMemoryBarrier2(state_a_vk,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT,
                        VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT);
                    compute_cmd_->BufferMemoryBarrier2(control_vk,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                        VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_HOST_READ_BIT);
                    compute_cmd_->BufferMemoryBarrier2(indirect_vk,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                        VK_ACCESS_2_SHADER_WRITE_BIT,
                        VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
                }
            }
        }

        if (!compute_cmd_->End())
            return false;
        ::hgl::render::vulkan::GpuSubmissionToken token{};
        if (!compute_queue_->Submit(compute_cmd_, nullptr, 0, nullptr, 0, &token))
            return false;
        last_token_ = token;
        pending_submission_ = true;
        return true;
    }

    bool GPUParticleSimulation::WaitLastSubmit()
    {
        if (!initialized_ || !compute_queue_)
            return false;
        if (!pending_submission_)
            return true;
        const bool completed = compute_queue_->WaitLastSubmitFence();
        if (completed)
            pending_submission_ = false;
        return completed;
    }

    bool GPUParticleSimulation::IsLastSubmitComplete() const
    {
        if (!pending_submission_)
            return true;
        const ::hgl::render::vulkan::Queue *queue = compute_queue_;
        if (!initialized_ || !queue || !last_token_.IsValid())
            return false;
        return queue->IsSubmissionComplete(last_token_);
    }

    bool GPUParticleSimulation::Readback(ValueArray<ParticleState> &out_states,
                                         ParticleSimulationControl &out_control) const
    {
        out_states.Clear();
        if (!initialized_)
            return false;

        void *ctrl_map = control_->Map(0u, sizeof(ParticleSimulationControl));
        if (!ctrl_map)
            return false;
        std::memcpy(&out_control, ctrl_map, sizeof(ParticleSimulationControl));
        control_->Unmap();

        const uint32_t count = out_control.active_count;
        if (count > capacity_)
        {
            MLogErrorF(SceneParticle,"[GPUParticleSimulation] 活跃数 {} 超过容量 {}", count, capacity_);
            return false;
        }
        if (count == 0u)
            return true;

        void *state_map = state_a_->Map(0u, static_cast<VkDeviceSize>(count) * sizeof(ParticleState));
        if (!state_map)
            return false;
        out_states.Resize(static_cast<int>(count));
        std::memcpy(out_states.GetData(), state_map,
                    static_cast<size_t>(count) * sizeof(ParticleState));
        state_a_->Unmap();
        return true;
    }

    bool GPUParticleSimulation::ReadbackIndirect(uint32_t out_args[3]) const
    {
        if (!initialized_ || !out_args)
            return false;
        void *map = indirect_->Map(0u, 12u);
        if (!map)
            return false;
        std::memcpy(out_args, map, 12u);
        indirect_->Unmap();
        return true;
    }

    void GPUParticleSimulation::Shutdown(const bool wait_for_device_idle)
    {
        if (!device_)
        {
            initialized_ = false;
            pending_submission_ = false;
            return;
        }

        if (wait_for_device_idle)
        {
            if (compute_queue_)
                compute_queue_->WaitLastSubmitFence();
            device_->WaitIdle();
            pending_submission_ = false;
        }
        else
        {
            if (pending_submission_ && !IsLastSubmitComplete())
            {
                MLogErrorF(SceneParticle,"[GPUParticleSimulation] 退休取消：提交完成证据不足，资源保留");
                return;
            }
            pending_submission_ = false;
        }

        if (shader_manager_)
        {
            auto release_or_retire = [this](::hgl::render::vulkan::ComputePipeline *&pipeline)
            {
                if (!pipeline)
                    return;
                const auto handle = shader_manager_->HandleOfComputePipeline(pipeline);
                if (!(last_token_.IsValid() && handle.IsValid()
                   && shader_manager_->RetireComputePipeline(handle, last_token_, "ParticleSimulation.Shutdown")))
                    shader_manager_->ReleaseComputePipeline(pipeline);
                pipeline = nullptr;
            };
            release_or_retire(spawn_pipeline_);
            release_or_retire(update_pipeline_);
            release_or_retire(compact_pipeline_);
        }
        spawn_pipeline_ = nullptr;
        update_pipeline_ = nullptr;
        compact_pipeline_ = nullptr;
        last_token_.Reset();

        if (state_a_) { ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(state_a_); state_a_ = nullptr; }
        if (state_b_) { ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(state_b_); state_b_ = nullptr; }
        if (control_) { ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(control_); control_ = nullptr; }
        if (indirect_) { ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(indirect_); indirect_ = nullptr; }
        if (modules_) { ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(modules_); modules_ = nullptr; }

        compute_cmd_ = nullptr;
        compute_queue_ = nullptr;
        shader_manager_ = nullptr;
        device_ = nullptr;
        graphics_ = nullptr;
        initialized_ = false;
    }
}
