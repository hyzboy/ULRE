#include<hgl/ecs/support/particle/ParticleRenderPipeline.h>
#include <hgl/ecs/support/render/RenderProfileRuntime.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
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
using namespace hgl::vulkan;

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
        case ParticleRenderStatus::InvalidConfig: return "InvalidConfig";
        case ParticleRenderStatus::SimulationFailed: return "SimulationFailed";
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

    bool ParticleRenderPipeline::EnsureDevice()
    {
        if(device_)
            return true;
        if(!context_)
            return false;

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        if(!gc)
            return false;

        device_ = context_->Environment().GetGPUDevice();
        if(!device_)
            device_ = gc->GetDevice();
        return device_ != nullptr;
    }

    bool ParticleRenderPipeline::InitializeRenderResources()
    {
        if(initialized_)
            return true;
        if(!context_)
            return false;

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        if(!EnsureDevice() || !gc)
            return false;
        ShaderProgramManager *mat_mgr = gc->GetMaterialManager();
        if(!mat_mgr)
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

    bool ParticleRenderPipeline::EnsurePipeline(::hgl::vulkan::RenderPass *active_pass)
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

    ParticleRenderPipeline::EmitterRecord *ParticleRenderPipeline::FindEmitter(
        const ComponentRow::Identity &identity)
    {
        for(int i = 0; i < emitters_.GetCount(); ++i)
            if(emitters_[i] && emitters_[i]->identity == identity)
                return emitters_[i];
        return nullptr;
    }

    const ParticleRenderPipeline::EmitterRecord *ParticleRenderPipeline::FindEmitter(
        const ComponentRow::Identity &identity) const
    {
        for(int i = 0; i < emitters_.GetCount(); ++i)
            if(emitters_[i] && emitters_[i]->identity == identity)
                return emitters_[i];
        return nullptr;
    }

    ParticleEmitterComponent *ParticleRenderPipeline::FindCurrentComponent(
        const ComponentRow::Identity &identity) const
    {
        if(!context_ || !identity.IsValid())
            return nullptr;
        if(!context_->IsComponentIdentityCurrent<ParticleEmitterComponent>(identity))
            return nullptr;
        Entity *entity = context_->GetEntity(identity.entity);
        if(!entity)
            return nullptr;
        ParticleEmitterComponent *component = entity->GetComponent<ParticleEmitterComponent>();
        if(!component
         || !(component->GetIdentity(ComponentType::ParticleEmitter) == identity))
            return nullptr;
        return component;
    }

    bool ParticleRenderPipeline::EnsureEmitterSimulation(EmitterRecord &record, const uint32_t capacity)
    {
        if(record.simulation && record.simulation->IsInitialized()
         && record.capacity == capacity && record.groups_x == 1u)
            return true;

        if(!EnsureDevice())
            return false;
        GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        if(!gc)
            return false;

        if(!record.simulation)
            record.simulation = new scene::particle::GPUParticleSimulation();
        if(!record.simulation->Initialize(gc, capacity, 1u))
            return false;

        record.capacity = capacity;
        record.groups_x = 1u;
        record.published = true;
        return true;
    }

    ParticleRetiredTask::ParticleRetiredTask(ECSContext *context,
                                             const hgl::SharedPtr<ParticleRetiredTracker> &tracker,
                                             const ComponentRow::Identity &identity,
                                             const bool drawn,
                                             const uint64_t graphics_ready_epoch)
        : context(context), tracker(tracker), identity(identity), drawn(drawn),
          graphics_ready_epoch(graphics_ready_epoch)
    {
    }

    bool ParticleRetiredTask::Ready() const
    {
        const scene::particle::GPUParticleSimulation *sim = simulation;
        if(!sim)
            return true;
        if(!sim->IsLastSubmitComplete())
            return false;
        if(drawn)
        {
            if(!context)
                return false;
            const uint64_t proven =
                context->Environment().GetProvenCompletedSerial();
            if(graphics_ready_epoch == 0u || proven < graphics_ready_epoch)
                return false;
        }
        return true;
    }

    void ParticleRetiredTask::Execute()
    {
        if(simulation)
        {
            simulation->Shutdown(false);
            simulation = nullptr;
        }
        if(tracker.get())
        {
            for(int i = 0; i < tracker->identities.GetCount(); ++i)
            {
                if(tracker->identities[i] == identity)
                {
                    tracker->identities.Delete(i);
                    break;
                }
            }
            if(tracker->pending > 0u)
                --tracker->pending;
            ++tracker->completed;
        }
    }

    void ParticleRenderPipeline::ScheduleRetirement(EmitterRecord &record)
    {
        if(record.simulation)
        {
            const bool drawn = record.was_drawn || record.draw_submitted > 0u;
            const uint64_t graphics_ready_epoch = (drawn && context_)
                ? context_->Environment().GetGraphicsSubmitSerial() : 0u;

            if(!retired_tracker_)
                retired_tracker_ = hgl::SharedPtr<ParticleRetiredTracker>(new ParticleRetiredTracker());
            ParticleRetiredTask *item = new ParticleRetiredTask(
                context_, retired_tracker_, record.identity, drawn, graphics_ready_epoch);
            item->simulation = record.simulation.Detach();

            hgl::SharedPtr<WorldRetirementPayload> owned(item);
            const bool queued = context_
                && context_->GetRetirementQueue().SubmitOwned(owned);
            if(!queued)
            {
                hgl::SharedPtr<WorldRetirementPayload> *slot = local_retired_.Create();
                *slot = owned;
            }
            ++retired_tracker_->pending;
            retired_tracker_->identities.Add(record.identity);
        }
        record.simulation = nullptr;
        record.published = false;
        record.status = ParticleEmitterStatus::Pending;
    }

    void ParticleRenderPipeline::PumpRetiredManual()
    {
        for(int i = local_retired_.GetCount() - 1; i >= 0; --i)
        {
            hgl::SharedPtr<WorldRetirementPayload> *slot = local_retired_[i];
            if(!slot || !*slot || !(*slot)->Ready())
                continue;
            const hgl::SharedPtr<WorldRetirementPayload> item = *slot;
            local_retired_.DeleteOwnedElementAtPosition(i);
            item->Execute();
        }
        if(retired_tracker_)
        {
            stats_.retired_pending = retired_tracker_->pending;
            stats_.retired_completed = retired_tracker_->completed;
        }
    }

    void ParticleRenderPipeline::UpdateStats()
    {
        uint32_t total_capacity = 0u;
        uint32_t groups = 0u;
        for(int i = 0; i < emitters_.GetCount(); ++i)
        {
            const EmitterRecord *record = emitters_[i];
            if(!record || !record->published)
                continue;
            if(record->capacity > UINT32_MAX - total_capacity)
                total_capacity = UINT32_MAX;
            else
                total_capacity += record->capacity;
            if(record->groups_x == 1u)
                groups = 1u;
        }

        stats_.published_emitters = static_cast<uint32_t>(emitters_.GetCount());
        const uint32_t active_emitters = static_cast<uint32_t>(emitters_.GetCount());
        stats_.bound = active_emitters > 0u;
        stats_.capacity = total_capacity;
        stats_.groups_x = groups;
        stats_.retired_pending = retired_tracker_ ? retired_tracker_->pending : 0u;
        stats_.retired_completed = retired_tracker_ ? retired_tracker_->completed : retired_completed_;
        stats_.tick_count = tick_count_;
        stats_.steps_submitted = steps_submitted_;
        if(emitters_.IsEmpty())
        {
            stats_.source_ready = false;
            stats_.drawn_emitters = 0u;
        }
    }

    void ParticleRenderPipeline::SyncComponents()
    {
        if(!context_)
            return;

        PumpRetiredManual();

        for(int i = emitters_.GetCount() - 1; i >= 0; --i)
        {
            EmitterRecord *record = emitters_[i];
            if(!record)
            {
                emitters_.DeleteOwnedElementAtPosition(i);
                continue;
            }

            ParticleEmitterComponent *component = FindCurrentComponent(record->identity);
            bool keep = false;
            if(component)
            {
                if(!component->enabled)
                {
                    component->status = ParticleEmitterStatus::Disabled;
                    component->status_reason = "disabled";
                }
                else
                {
                    const char *reason = nullptr;
                    if(!ValidateParticleEmitterConfig(*component, &reason))
                    {
                        component->status = ParticleEmitterStatus::InvalidConfig;
                        component->status_reason = reason ? reason : "invalid_config";
                    }
                    else
                    {
                        uint32_t bad_index = UINT32_MAX;
                        if(!scene::particle::ValidateComputeParticlePlan(component->module_plan, bad_index))
                        {
                            component->status = ParticleEmitterStatus::InvalidConfig;
                            component->status_reason = "unsupported_module";
                        }
                        else
                        {
                            keep = true;
                        }
                    }
                }
            }

            if(keep)
                continue;

            scheduler_.Remove(record->identity);
            ScheduleRetirement(*record);
            emitters_.DeleteOwnedElementAtPosition(i);
        }

        ValueArray<ParticleEmitterComponent *> components;
        context_->GetComponents<ParticleEmitterComponent>(components);
        for(int ci = 0; ci < components.GetCount(); ++ci)
        {
            ParticleEmitterComponent *component = components[ci];
            if(!component || !component->GetOwner())
                continue;

            const ComponentRow::Identity identity =
                component->GetIdentity(ComponentType::ParticleEmitter);
            if(!identity.IsValid()
             || !context_->IsComponentIdentityCurrent<ParticleEmitterComponent>(identity))
                continue;

            if(!component->enabled)
            {
                component->status = ParticleEmitterStatus::Disabled;
                component->status_reason = "disabled";
                continue;
            }

            const char *reason = nullptr;
            if(!ValidateParticleEmitterConfig(*component, &reason))
            {
                component->status = ParticleEmitterStatus::InvalidConfig;
                component->status_reason = reason ? reason : "invalid_config";
                continue;
            }
            uint32_t bad_index = UINT32_MAX;
            if(!scene::particle::ValidateComputeParticlePlan(component->module_plan, bad_index))
            {
                component->status = ParticleEmitterStatus::InvalidConfig;
                component->status_reason = "unsupported_module";
                continue;
            }
            if(!EnsureDevice())
            {
                component->status = ParticleEmitterStatus::Pending;
                component->status_reason = "device_unavailable";
                continue;
            }

            EmitterRecord *record = FindEmitter(identity);
            if(record && record->capacity != component->capacity)
            {
                scheduler_.Remove(identity);
                ScheduleRetirement(*record);
                for(int j = 0; j < emitters_.GetCount(); ++j)
                    if(emitters_[j] == record)
                    {
                        emitters_.DeleteOwnedElementAtPosition(j);
                        break;
                    }
                record = nullptr;
            }

            if(!record)
            {
                record = emitters_.Create();
                if(!record)
                {
                    component->status = ParticleEmitterStatus::Failed;
                    component->status_reason = "allocation_failed";
                    continue;
                }
                record->identity = identity;
                record->capacity = 0u;
                record->groups_x = 1u;
            }

            if(!EnsureEmitterSimulation(*record, component->capacity))
            {
                component->status = ParticleEmitterStatus::Failed;
                component->status_reason = "simulation_init_failed";
                scheduler_.Remove(identity);
                ScheduleRetirement(*record);
                for(int j = 0; j < emitters_.GetCount(); ++j)
                    if(emitters_[j] == record)
                    {
                        emitters_.DeleteOwnedElementAtPosition(j);
                        break;
                    }
                continue;
            }

            record->published = true;
            record->published_revision = component->requested_revision;
            record->paused = component->paused;
            record->status = component->paused
                ? ParticleEmitterStatus::Paused : ParticleEmitterStatus::Running;

            component->published_revision = component->requested_revision;
            component->published_capacity = component->capacity;
            component->status = record->status;
            component->status_reason.Clear();

            scheduler_.Ensure(identity, *component);
        }

        UpdateStats();
    }

    void ParticleRenderPipeline::RunBuild()
    {
        SyncComponents();
    }

    void ParticleRenderPipeline::AdvanceWorldTick(float delta_time)
    {
        if(!context_)
            return;

        PumpRetiredManual();
        SyncComponents();
        ++tick_count_;

        for(int i = 0; i < emitters_.GetCount(); ++i)
        {
            EmitterRecord *record = emitters_[i];
            if(!record || !record->published || !record->simulation)
                continue;

            ParticleEmitterComponent *component = FindCurrentComponent(record->identity);
            if(!component || !component->enabled)
                continue;

            const bool allow_submit = record->simulation->IsLastSubmitComplete();

            ParticleEmitterTickOutput out;
            ParticleEmitterStatus status = ParticleEmitterStatus::Pending;
            const bool advanced = scheduler_.AdvanceTick(
                record->identity, *component, static_cast<double>(delta_time),
                allow_submit, out, status);

            record->status = status;
            component->status = status;

            if(!advanced)
            {
                if(status == ParticleEmitterStatus::InvalidConfig)
                    component->status_reason = "invalid_config";
                continue;
            }

            if(status == ParticleEmitterStatus::Paused)
            {
                record->paused = true;
                component->status_reason = "paused";
                continue;
            }

            record->paused = false;
            if(out.substep_count == 0u || !allow_submit)
                continue;

            uint32_t spawn_counts[kParticleEmitterMaxSubsteps]{};
            for(uint32_t s = 0u; s < out.substep_count; ++s)
                spawn_counts[s] = out.substeps[s].spawn_count;

            scene::particle::ParticleSpawnParams spawn_params;
            spawn_params.position[0] = component->spawn_position[0];
            spawn_params.position[1] = component->spawn_position[1];
            spawn_params.position[2] = component->spawn_position[2];
            spawn_params.position_spread = component->spawn_spread;
            spawn_params.velocity[0] = component->spawn_velocity[0];
            spawn_params.velocity[1] = component->spawn_velocity[1];
            spawn_params.velocity[2] = component->spawn_velocity[2];
            spawn_params.velocity_spread = component->spawn_velocity_spread;
            spawn_params.seed = component->seed;

            if(!record->simulation->SubmitSteps(
                    component->fixed_dt, spawn_counts, out.substep_count,
                    out.first_step_id, component->module_plan, spawn_params))
            {
                record->status = ParticleEmitterStatus::Failed;
                component->status = ParticleEmitterStatus::Failed;
                component->status_reason = "submit_steps_failed";
                continue;
            }

            steps_submitted_ += out.substep_count;
            record->published_revision = component->requested_revision;
            component->published_revision = component->requested_revision;
            component->published_step_id =
                out.substeps[out.substep_count - 1u].spawn_step_id + 1u;
            component->status = ParticleEmitterStatus::Running;
            component->status_reason.Clear();
        }

        UpdateStats();
    }

    bool ParticleRenderPipeline::GetStats(ParticleRenderStats &out) const
    {
        out = stats_;
        return true;
    }

    bool ParticleRenderPipeline::GetEmitterStats(const ComponentRow::Identity &identity,
                                                 ParticleEmitterRecordStats &out) const
    {
        out = ParticleEmitterRecordStats{};
        if(const EmitterRecord *record = FindEmitter(identity))
        {
            const scene::particle::GPUParticleSimulation *simulation = record->simulation;
            out.exists = true;
            out.published = record->published;
            out.drawable = record->published && simulation && simulation->IsInitialized();
            out.paused = record->paused;
            out.capacity = record->capacity;
            out.groups_x = record->groups_x;
            out.published_revision = record->published_revision;
            out.draw_submitted = record->draw_submitted;
            out.status = record->status;
            if(const ParticleEmitterScheduleRecord *schedule = scheduler_.Find(identity))
            {
                out.next_step_id = schedule->next_step_id;
                out.last_tick_substeps = schedule->last_tick_substeps;
                out.last_tick_spawn = schedule->last_tick_spawn;
                out.ticks = schedule->ticks;
                out.total_steps = schedule->total_steps;
                out.total_spawned = schedule->total_spawned;
                out.accumulated_time = schedule->accumulated_time;
            }
            return true;
        }

        if(retired_tracker_)
        {
            for(int i = 0; i < retired_tracker_->identities.GetCount(); ++i)
            {
                if(retired_tracker_->identities[i] == identity)
                {
                    out.exists = true;
                    out.retired = true;
                    out.published = false;
                    out.drawable = false;
                    return true;
                }
            }
        }
        return false;
    }

    bool ParticleRenderPipeline::GetEmitterStats(const EntityID entity,
                                                 ParticleEmitterRecordStats &out) const
    {
        for(int i = 0; i < emitters_.GetCount(); ++i)
        {
            const EmitterRecord *record = emitters_[i];
            if(record && record->identity.entity == entity)
                return GetEmitterStats(record->identity, out);
        }
        if(retired_tracker_)
        {
            for(int i = 0; i < retired_tracker_->identities.GetCount(); ++i)
            {
                const ComponentRow::Identity &id = retired_tracker_->identities[i];
                if(id.entity == entity)
                    return GetEmitterStats(id, out);
            }
        }
        out = ParticleEmitterRecordStats{};
        return false;
    }

    bool ParticleRenderPipeline::ReadbackEmitterForDiagnostics(
        const ComponentRow::Identity &identity,
        ValueArray<scene::particle::ParticleState> &out_states,
        scene::particle::ParticleSimulationControl &out_control,
        uint32_t out_indirect[3])
    {
        if(!context_)
            return false;
        EmitterRecord *record = FindEmitter(identity);
        if(!record || !record->simulation || !record->simulation->IsInitialized())
            return false;
        if(!context_->IsComponentIdentityCurrent<ParticleEmitterComponent>(identity))
            return false;
        if(!record->simulation->WaitLastSubmit())
            return false;
        if(!record->simulation->Readback(out_states, out_control))
            return false;
        if(!record->simulation->ReadbackIndirect(out_indirect))
            return false;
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

    void ParticleRenderPipeline::Render(::hgl::vulkan::RenderCmdBuffer *cmd)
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

        PumpRetiredManual();

        if(emitters_.IsEmpty())
        {
            UpdateStats();
            stats_.last_status = ParticleRenderStatus::NoSource;
            stats_.source_ready = false;
            stats_.drawn_emitters = 0u;
            return;
        }

        GraphicsContext *gc = context_->Environment().GetGraphicsContext();
        if(!gc || !InitializeRenderResources())
        {
            stats_.last_status = ParticleRenderStatus::PipelineUnavailable;
            stats_.source_ready = false;
            stats_.drawn_emitters = 0u;
            return;
        }

        ::hgl::vulkan::RenderPass *active_pass = nullptr;
        if(::hgl::vulkan::IRenderTarget *target = context_->Environment().GetRenderTarget())
            active_pass = target->GetRenderPass();
        if(!active_pass || active_pass->GetColorCount() == 0u)
        {
            stats_.last_status = ParticleRenderStatus::NoColorPass;
            stats_.source_ready = false;
            stats_.drawn_emitters = 0u;
            return;
        }
        if(context_->Runner().PassScope().IsCardShadowLayerPass())
        {
            stats_.last_status = ParticleRenderStatus::NoColorPass;
            stats_.source_ready = false;
            stats_.drawn_emitters = 0u;
            return;
        }

        if(!EnsurePipeline(active_pass))
        {
            stats_.last_status = ParticleRenderStatus::PipelineUnavailable;
            stats_.source_ready = false;
            stats_.drawn_emitters = 0u;
            return;
        }

        uint32_t limit_x = testing_limit_x_;
        uint32_t limit_y = testing_limit_y_;
        uint32_t limit_z = testing_limit_z_;
        uint32_t limit_total = testing_limit_total_;

        if(!testing_dispatch_limits_)
        {
            const ::hgl::vulkan::PhysicalDevice *physical = device_
                ? device_->GetPhyDevice() : nullptr;
            const VkPhysicalDeviceMeshShaderPropertiesEXT &mesh_props =
                physical ? physical->GetMeshShaderProperties()
                         : VkPhysicalDeviceMeshShaderPropertiesEXT{};
            limit_x = mesh_props.maxMeshWorkGroupCount[0];
            limit_y = mesh_props.maxMeshWorkGroupCount[1];
            limit_z = mesh_props.maxMeshWorkGroupCount[2];
            limit_total = mesh_props.maxMeshWorkGroupTotalCount;
        }

        const uint32_t active_cam_row = context_->GetActiveCameraRow();
        const uint64_t addr_global = gc->GetGlobalAddressesAddress();
        const uint64_t addr_world = context_->GPUResources().GetWorldAddressesAddress();

        bool pipeline_use_recorded = false;
        bool pipeline_bound = false;
        bool has_error = false;
        ParticleRenderStatus first_error = ParticleRenderStatus::Ok;
        uint32_t drawn_emitters = 0u;
        uint32_t drawn_capacity = 0u;
        const auto record_error = [&](const ParticleRenderStatus status)
        {
            if(!has_error)
            {
                has_error = true;
                first_error = status;
            }
        };

        for(int i = 0; i < emitters_.GetCount(); ++i)
        {
            EmitterRecord *record = emitters_[i];
            if(!record || !record->published || !record->simulation)
                continue;
            ParticleEmitterComponent *component = FindCurrentComponent(record->identity);
            if(!component || !component->enabled)
                continue;

            if(!record->simulation->IsInitialized())
            {
                record_error(ParticleRenderStatus::ProducerNotInitialized);
                continue;
            }

            const uint32_t groups_x = record->groups_x;
            const uint32_t capacity = record->capacity;
            if(groups_x != 1u)
            {
                record_error(ParticleRenderStatus::UnsupportedDispatch);
                continue;
            }

            ::hgl::vulkan::Device *sim_device = record->simulation->GetRenderDevice();
            if(!sim_device || sim_device != device_)
            {
                record_error(ParticleRenderStatus::DeviceMismatch);
                continue;
            }

            const uint64_t total_groups = static_cast<uint64_t>(groups_x) * capacity;
            if(limit_x == 0u || limit_y == 0u || limit_z == 0u || limit_total == 0u
             || groups_x > limit_x || capacity == 0u || capacity > limit_y
             || 1u > limit_z || total_groups > limit_total)
            {
                MLogErrorF(ECSRender,"[ParticleRenderPipeline] 单次 mesh 派发超限：groups_x={} capacity={} limit=({},{},{}) total_limit={}",
                          groups_x, capacity, limit_x, limit_y, limit_z,
                          static_cast<unsigned long long>(limit_total));
                record_error(ParticleRenderStatus::UnsupportedDispatch);
                continue;
            }

            ::hgl::vulkan::Buffer *state_buffer = record->simulation->GetRenderStateBuffer();
            ::hgl::vulkan::Buffer *indirect_buffer = record->simulation->GetRenderIndirectBuffer();
            ::hgl::vulkan::GPUBuffer *state_gpu = state_buffer ? state_buffer->GetGPUBuffer() : nullptr;
            ::hgl::vulkan::GPUBuffer *indirect_gpu = indirect_buffer ? indirect_buffer->GetGPUBuffer() : nullptr;
            if(!state_gpu || !indirect_gpu)
            {
                record_error(ParticleRenderStatus::ProducerNotInitialized);
                continue;
            }

            if(!pipeline_use_recorded)
            {
                if(!detail::RecordPipelineReadUse(cmd, pipeline_handle_, "particle-pipeline"))
                {
                    record_error(ParticleRenderStatus::PipelineUnavailable);
                    break;
                }
                pipeline_use_recorded = true;
            }

            if(!detail::RecordBufferReadUse(cmd, state_buffer->GetResourceIdentity(), "Particle:state")
             || !detail::RecordBufferReadUse(cmd, indirect_buffer->GetResourceIdentity(), "Particle:indirect"))
            {
                record_error(ParticleRenderStatus::PipelineUnavailable);
                continue;
            }

            if(!pipeline_bound)
            {
                cmd->BindPipeline(pipeline_);
                cmd->ApplyPipelineState(pipeline_config_);
                gc->BindGlobalDescriptorSets(cmd, material_->GetPipelineLayout());
                pipeline_bound = true;
            }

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
            ++record->draw_submitted;
            record->was_drawn = true;
            ++stats_.draw_submitted;
            ++drawn_emitters;
            if(capacity > UINT32_MAX - drawn_capacity)
                drawn_capacity = UINT32_MAX;
            else
                drawn_capacity += capacity;
        }

        stats_.drawn_emitters = drawn_emitters;
        stats_.source_ready = drawn_emitters > 0u;
        if(drawn_emitters > 0u)
            stats_.last_status = ParticleRenderStatus::Ok;
        else if(has_error)
            stats_.last_status = first_error;
        else
            stats_.last_status = ParticleRenderStatus::NoSource;

        if (profile_runtime)
        {
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           drawn_capacity, reinterpret_cast<uint64_t>(this));
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkItems,
                                           stats_.draw_submitted, reinterpret_cast<uint64_t>(this));
        }
    }

    void ParticleRenderPipeline::Shutdown()
    {
        const bool has_resources = initialized_ || material_ || pipeline_ || device_
            || !emitters_.IsEmpty()
            || (retired_tracker_ && retired_tracker_->pending > 0u);
        if(!has_resources)
            return;

        // 已排入世界退休队列的任务由队列持有；绝不 CancelOwner 丢弃证据。
        if(device_ && !device_->WaitIdle())
        {
            shutdown_deferred_ = true;
            MLogErrorF(ECSRender,"[ParticleRenderPipeline] Shutdown 推迟：GPU 完成未被证明，资源保留");
            return;
        }

        if(context_)
            context_->GetRetirementQueue().ForceDrain();
        for(int i = local_retired_.GetCount() - 1; i >= 0; --i)
        {
            hgl::SharedPtr<WorldRetirementPayload> *slot = local_retired_[i];
            if(!slot || !*slot)
                continue;
            const hgl::SharedPtr<WorldRetirementPayload> item = *slot;
            local_retired_.DeleteOwnedElementAtPosition(i);
            item->Execute();
        }
        retired_tracker_ = nullptr;

        for(int i = 0; i < emitters_.GetCount(); ++i)
        {
            EmitterRecord *record = emitters_[i];
            if(record && record->simulation)
            {
                record->simulation->Shutdown(false);
                record->simulation = nullptr;
            }
        }
        emitters_.Clear();
        scheduler_.Clear();

        if(material_)
        {
            GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
            ShaderProgramManager *mat_mgr = gc ? gc->GetMaterialManager() : nullptr;
            if(mat_mgr)
                mat_mgr->Release(material_);
            material_ = nullptr;
        }

        stats_ = ParticleRenderStats{};
        pipeline_ = nullptr;
        pipeline_render_pass_ = nullptr;
        pipeline_handle_ = PipelineHandle();
        device_ = nullptr;
        initialized_ = false;
        shutdown_deferred_ = false;
        retired_completed_ = 0u;
        tick_count_ = 0u;
        steps_submitted_ = 0u;
    }
}
