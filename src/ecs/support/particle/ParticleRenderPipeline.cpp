#include<hgl/ecs/support/particle/ParticleRenderPipeline.h>
#include <hgl/ecs/support/render/RenderProfileRuntime.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/ecs/support/line/LineBufferCommon.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/particle/ParticleSimulation.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/RootAddressPush.h>
#include<hgl/scene/ubo/GlobalAddresses.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/mtl/ScenePassProfileResolver.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/GPUBuffer.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

using namespace hgl::scene;
using namespace hgl::mtl;
using namespace hgl::render::vulkan;

namespace hgl::ecs
{
    const AnsiString ParticleRenderPipeline::kName{"Particle"};

    const char *GetParticleRenderStatusName(const ParticleRenderStatus status) noexcept
    {
        switch(status)
        {
        case ParticleRenderStatus::Ok: return "Ok";
        case ParticleRenderStatus::NoSource: return "NoSource";
        case ParticleRenderStatus::ProducerNotInitialized: return "ProducerNotInitialized";
        case ParticleRenderStatus::DeviceMismatch: return "DeviceMismatch";
        case ParticleRenderStatus::UnsupportedDispatch: return "UnsupportedDispatch";
        case ParticleRenderStatus::PipelineUnavailable: return "PipelineUnavailable";
        case ParticleRenderStatus::NoColorPass: return "NoColorPass";
        default: return "Unknown";
        }
    }

    ParticleRenderPipeline::ParticleRenderPipeline(ECSContext *context)
        : context_(context)
    {
    }

    ParticleRenderPipeline::~ParticleRenderPipeline()
    {
        Shutdown();

        if(shutdown_deferred_)
            MLogErrorF(ECSRender,"[ParticleRenderPipeline] destructor: GPU completion not proven; resources retained");
    }

    bool ParticleRenderPipeline::BindSimulation(scene::particle::GPUParticleSimulation *simulation)
    {
        if(!context_ || !simulation)
            return false;

        simulation_ = simulation;
        stats_.bound = true;
        stats_.source_ready = false;
        stats_.last_status = ParticleRenderStatus::ProducerNotInitialized;
        return true;
    }

    void ParticleRenderPipeline::UnbindSimulation()
    {
        simulation_ = nullptr;
        stats_.bound = false;
        stats_.source_ready = false;
        stats_.capacity = 0u;
        stats_.groups_x = 0u;
        stats_.last_status = ParticleRenderStatus::NoSource;
    }

    bool ParticleRenderPipeline::GetStats(ParticleRenderStats &out) const
    {
        out = stats_;
        return true;
    }

    bool ParticleRenderPipeline::GetPresentationFacts(
        presentation::FamilyPresentationFacts &out) const
    {
        out = presentation::FamilyPresentationFacts{};
        out.family = presentation::PresentationFamily::ParticleGPU;
        out.stable_id = 1u;
        out.pass_slot = RenderPassSlot::Main;
        out.pass_route = RenderPassRoute::Color;
        out.revision = stats_.draw_submitted;
        out.item_count = stats_.capacity;
        out.visible = stats_.bound && stats_.source_ready;
        out.drawable = out.visible && stats_.last_status == ParticleRenderStatus::Ok;
        return true;
    }

    void ParticleRenderPipeline::SetMeshDispatchLimitsForTesting(const uint32_t x, const uint32_t y,
                                                                 const uint32_t z, const uint32_t total)
    {
        testing_dispatch_limits_ = true;
        testing_limit_x_ = x;
        testing_limit_y_ = y;
        testing_limit_z_ = z;
        testing_limit_total_ = total;
    }

    void ParticleRenderPipeline::ClearMeshDispatchLimitsForTesting()
    {
        testing_dispatch_limits_ = false;
        testing_limit_x_ = testing_limit_y_ = testing_limit_z_ = testing_limit_total_ = 0u;
    }

    bool ParticleRenderPipeline::Initialize()
    {
        if(initialized_)
            return true;

        if(!context_)
            return false;

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        if(!gc)
            return false;

        device_ = context_->Environment().GetGPUDevice();
        if(!device_)
            device_ = gc->GetDevice();
        ShaderProgramManager *mat_mgr = gc->GetMaterialManager();
        if(!device_ || !mat_mgr)
            return false;

        static const scene::GeometryVertexFormat gvf{
            {::hgl::render::VertexSemantic::Position, VF_V3F},
            {::hgl::render::VertexSemantic::Color, VF_V4F},
        };

        ::hgl::mtl::MaterialRecipe recipe{};
        recipe.domain = ::hgl::mtl::MaterialDomain::VertexColor;
        recipe.recipe_name = "GPUParticle.ParticleQuad";
        recipe.mesh_shader_mode = ::hgl::mtl::MeshShaderMode::ParticleQuad;
        recipe.has_compile_defines = true;
        recipe.compile_defines.push_back("HGL_PARTICLE_QUAD");
        ::hgl::mtl::NormalizeRecipe(recipe);

        ::hgl::mtl::ResolvedMaterial definition{};
        if(!::hgl::mtl::ResolveMaterialFromRecipe(recipe, definition))
        {
            MLogErrorF(ECSRender,"[ParticleRenderPipeline] 无法解析 VertexColor 粒子材质");
            return false;
        }

        ::hgl::mtl::MaterialBuildRequest request{};
        request.recipe = recipe;
        request.primitive_type = ::hgl::render::PrimitiveType::Triangles;
        request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
        request.shader_program_purpose = ::hgl::mtl::ShaderProgramPurpose::ForwardColor;

        if(!scene::SelectCurrentScenePassProfileRequest(
                definition, request, request.render_template_request))
        {
            MLogErrorF(ECSRender,"[ParticleRenderPipeline] 无法选择粒子前向材质模板");
            return false;
        }

        material_ = mat_mgr->AcquireShaderProgram(request);
        if(!material_)
        {
            MLogErrorF(ECSRender,"[ParticleRenderPipeline] 无法创建 ParticleQuad 材质程序");
            return false;
        }

        pipeline_config_ = ::hgl::mtl::MakeSolid3DConfig();
        pipeline_config_.cull_mode = ::hgl::mtl::MaterialCullMode::None;
        initialized_ = true;
        return true;
    }

    bool ParticleRenderPipeline::EnsurePipeline(::hgl::render::vulkan::RenderPass *active_pass)
    {
        if(!active_pass || !material_)
            return false;

        if(pipeline_render_pass_ == active_pass && pipeline_ && pipeline_handle_.IsValid())
            return true;

        pipeline_ = active_pass->CreatePipeline(material_, pipeline_config_);
        pipeline_render_pass_ = pipeline_ ? active_pass : nullptr;
        pipeline_handle_ = pipeline_ ? active_pass->HandleOfPipeline(pipeline_) : PipelineHandle{};
        return pipeline_ && pipeline_handle_.IsValid();
    }

    void ParticleRenderPipeline::Render(::hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if(!cmd || !context_)
            return;

        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementRecord), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementRecord, profile_context);

        if(!simulation_)
        {
            stats_.last_status = ParticleRenderStatus::NoSource;
            stats_.source_ready = false;
            return;
        }

        stats_.bound = true;
        if(!simulation_->IsInitialized())
        {
            stats_.last_status = ParticleRenderStatus::ProducerNotInitialized;
            stats_.source_ready = false;
            return;
        }

        stats_.capacity = simulation_->GetRenderCapacity();
        stats_.groups_x = simulation_->GetRenderGroupsX();

        if(stats_.groups_x != 1u)
        {
            stats_.last_status = ParticleRenderStatus::UnsupportedDispatch;
            stats_.source_ready = false;
            return;
        }

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        if(!gc)
        {
            stats_.last_status = ParticleRenderStatus::PipelineUnavailable;
            stats_.source_ready = false;
            return;
        }

        ::hgl::render::vulkan::Device *sim_device = simulation_->GetRenderDevice();
        if(!device_ && !Initialize())
        {
            stats_.last_status = ParticleRenderStatus::PipelineUnavailable;
            stats_.source_ready = false;
            return;
        }
        if(!sim_device || sim_device != device_)
        {
            stats_.last_status = ParticleRenderStatus::DeviceMismatch;
            stats_.source_ready = false;
            return;
        }

        uint32_t limit_x = testing_limit_x_;
        uint32_t limit_y = testing_limit_y_;
        uint32_t limit_z = testing_limit_z_;
        uint32_t limit_total = testing_limit_total_;

        if(!testing_dispatch_limits_)
        {
            const ::hgl::render::vulkan::PhysicalDevice *physical = device_->GetPhyDevice();
            const VkPhysicalDeviceMeshShaderPropertiesEXT &mesh_props =
                physical ? physical->GetMeshShaderProperties()
                         : VkPhysicalDeviceMeshShaderPropertiesEXT{};
            limit_x = mesh_props.maxMeshWorkGroupCount[0];
            limit_y = mesh_props.maxMeshWorkGroupCount[1];
            limit_z = mesh_props.maxMeshWorkGroupCount[2];
            limit_total = mesh_props.maxMeshWorkGroupTotalCount;
        }

        // 间接命令为 {1, alive, 1}，模拟器保证 alive <= capacity。只凭容量即可
        // 在不读回 GPU 的情况下保证命令不越过设备单次 mesh dispatch 上限。
        const uint64_t total_groups = static_cast<uint64_t>(stats_.groups_x) * stats_.capacity;
        if(limit_x == 0u || limit_y == 0u || limit_z == 0u || limit_total == 0u
         || stats_.groups_x > limit_x || stats_.capacity == 0u || stats_.capacity > limit_y
         || 1u > limit_z || total_groups > limit_total)
        {
            MLogErrorF(ECSRender,"[ParticleRenderPipeline] 单次 mesh 派发超限：groups_x={} capacity={} limit=({},{},{}) total_limit={}",
                      stats_.groups_x, stats_.capacity, limit_x, limit_y, limit_z,
                      static_cast<unsigned long long>(limit_total));
            stats_.last_status = ParticleRenderStatus::UnsupportedDispatch;
            stats_.source_ready = false;
            return;
        }

        ::hgl::render::vulkan::Buffer *state_buffer = simulation_->GetRenderStateBuffer();
        ::hgl::render::vulkan::Buffer *indirect_buffer = simulation_->GetRenderIndirectBuffer();
        ::hgl::render::vulkan::GPUBuffer *state_gpu = state_buffer ? state_buffer->GetGPUBuffer() : nullptr;
        ::hgl::render::vulkan::GPUBuffer *indirect_gpu = indirect_buffer ? indirect_buffer->GetGPUBuffer() : nullptr;
        if(!state_gpu || !indirect_gpu)
        {
            stats_.last_status = ParticleRenderStatus::ProducerNotInitialized;
            stats_.source_ready = false;
            return;
        }

        ::hgl::render::vulkan::RenderPass *active_pass = nullptr;
        if(::hgl::render::vulkan::IRenderTarget *target = context_->Environment().GetRenderTarget())
            active_pass = target->GetRenderPass();
        if(!active_pass || active_pass->GetColorCount() == 0u)
        {
            stats_.last_status = ParticleRenderStatus::NoColorPass;
            stats_.source_ready = false;
            return;
        }
        if(context_->Runner().PassScope().IsCardShadowLayerPass())
        {
            stats_.last_status = ParticleRenderStatus::NoColorPass;
            stats_.source_ready = false;
            return;
        }

        if(!EnsurePipeline(active_pass))
        {
            stats_.last_status = ParticleRenderStatus::PipelineUnavailable;
            stats_.source_ready = false;
            return;
        }

        if(!detail::RecordPipelineReadUse(cmd, pipeline_handle_, "particle-pipeline"))
        {
            stats_.last_status = ParticleRenderStatus::PipelineUnavailable;
            stats_.source_ready = false;
            return;
        }

        if(!detail::RecordBufferReadUse(cmd, state_buffer->GetResourceIdentity(), "Particle:state")
         || !detail::RecordBufferReadUse(cmd, indirect_buffer->GetResourceIdentity(), "Particle:indirect"))
        {
            stats_.last_status = ParticleRenderStatus::PipelineUnavailable;
            stats_.source_ready = false;
            return;
        }

        cmd->BindPipeline(pipeline_);
        cmd->ApplyPipelineState(pipeline_config_);
        gc->BindGlobalDescriptorSets(cmd, material_->GetPipelineLayout());

        const uint32_t active_cam_row = context_->GetActiveCameraRow();
        const uint64_t addr_global = gc->GetGlobalAddressesAddress();
        const uint64_t addr_world = context_->GPUResources().GetWorldAddressesAddress();

        scene::PushRootAddresses(cmd,
                                 device_,
                                 material_->GetPipelineLayout(),
                                 addr_global,
                                 addr_world,
                                 nullptr,
                                 state_gpu,
                                 nullptr,
                                 nullptr,
                                 0u,
                                 nullptr,
                                 nullptr,
                                 nullptr,
                                 active_cam_row);

        cmd->DrawMeshTasksIndirect(indirect_gpu->GetVkDeviceBuffer(), 0u, 1u,
                                   sizeof(VkDrawMeshTasksIndirectCommandEXT));
        ++stats_.draw_submitted;
        stats_.last_status = ParticleRenderStatus::Ok;
        stats_.source_ready = true;
        if (profile_runtime)
        {
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           stats_.capacity, reinterpret_cast<uint64_t>(this));
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkItems,
                                           stats_.draw_submitted, reinterpret_cast<uint64_t>(this));
        }
    }

    void ParticleRenderPipeline::Shutdown()
    {
        const bool has_resources = initialized_ || material_ || pipeline_ || simulation_;
        if(!has_resources)
            return;

        if(device_ && !device_->WaitIdle())
        {
            shutdown_deferred_ = true;
            MLogErrorF(ECSRender,"[ParticleRenderPipeline] Shutdown 推迟：GPU 完成未被证明，资源保留");
            return;
        }

        if(material_)
        {
            GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
            ShaderProgramManager *mat_mgr = gc ? gc->GetMaterialManager() : nullptr;
            if(mat_mgr)
                mat_mgr->Release(material_);
            material_ = nullptr;
        }

        simulation_ = nullptr;
        stats_ = ParticleRenderStats{};
        pipeline_ = nullptr;
        pipeline_render_pass_ = nullptr;
        pipeline_handle_ = PipelineHandle();
        device_ = nullptr;
        initialized_ = false;
        shutdown_deferred_ = false;
    }
}
