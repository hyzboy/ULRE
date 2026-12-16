#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/ecs/support/line/LineBufferCommon.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/scene/asset/GeometryAssetRegistry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/scene/mesh/GeometryDataBuffer.h>
#include<hgl/scene/mesh/GeometryDrawRange.h>
#include<hgl/scene/RootAddressPush.h>
#include<hgl/scene/ubo/GlobalAddresses.h>
#include<hgl/scene/render/InstanceTransformMath.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/ScenePassProfileResolver.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/VKShaderProgram.h>
#include<hgl/vk/VKRenderPass.h>
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/vk/CommandBuffer.h>
#include<hgl/util/hash/FNV1a.h>
#include<hgl/log/Log.h>
#include<hgl/common/RenderOptions.h>
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cmath>

namespace hgl::ecs
{
    const AnsiString InstanceRenderPipeline::kName{"Instance"};

    namespace
    {
        // Unit quad in the local XZ plane with +Y as its front normal. This
        // matches the FaceCameraLocalY model convention (+Y faces the camera);
        // fixed-pixel width maps local X and height maps local Z.
        constexpr float kInstanceQuadPosition[6 * 3] =
        {
            -1.0f, 0.0f, -1.0f,
            -1.0f, 0.0f,  1.0f,
             1.0f, 0.0f, -1.0f,
             1.0f, 0.0f, -1.0f,
            -1.0f, 0.0f,  1.0f,
             1.0f, 0.0f,  1.0f
        };

        constexpr float kInstanceQuadColor[6 * 4] =
        {
            1.0f, 1.0f, 1.0f, 1.0f,
            1.0f, 1.0f, 1.0f, 1.0f,
            1.0f, 1.0f, 1.0f, 1.0f,
            1.0f, 1.0f, 1.0f, 1.0f,
            1.0f, 1.0f, 1.0f, 1.0f,
            1.0f, 1.0f, 1.0f, 1.0f
        };

        constexpr uint32_t kCircleSegments = 64u;
        constexpr uint32_t kCircleVertexCount = kCircleSegments * 3u;

        scene::GeometryVertexFormat MakeInstanceQuadVertexFormat()
        {
            scene::GeometryVertexFormat gvf{
                {graph::VertexSemantic::Position, VF_V3F},
                {graph::VertexSemantic::Color, VF_V4F},
            };
            return gvf;
        }

        ::hgl::mtl::VertexShaderNodeConfig MakeInstanceNodeConfig(uint32_t mode)
        {
            ::hgl::mtl::VertexShaderNodeConfig cfg = ::hgl::mtl::MakeDefault3DNodeConfig();
            cfg.input = ::hgl::mtl::VertexInputMode::Vec3Position;
            cfg.position_mapping = ::hgl::mtl::PositionMappingMode::Passthrough3D;
            cfg.projection = ::hgl::mtl::ProjectionMode::WorldCameraVP;
            if (mode == 0u)
            {
                cfg.orientation = ::hgl::mtl::OrientationMode::InstanceWorld;
                cfg.scale = ::hgl::mtl::ScaleMode::World;
            }
            else if (mode == 1u)
            {
                cfg.orientation = ::hgl::mtl::OrientationMode::InstanceFaceCameraLocalY;
                cfg.scale = ::hgl::mtl::ScaleMode::World;
            }
            else
            {
                cfg.orientation = ::hgl::mtl::OrientationMode::InstanceWorld;
                cfg.scale = ::hgl::mtl::ScaleMode::InstanceFixedPixelSize;
            }
            return cfg;
        }
    }//namespace

    InstanceRenderPipeline::InstanceRenderPipeline(ECSContext *context)
        : context_(context)
    {
    }

    InstanceRenderPipeline::~InstanceRenderPipeline()
    {
        Shutdown();
    }

    const AnsiString &InstanceRenderPipeline::GetName() const { return kName; }
    ECSContext *InstanceRenderPipeline::GetWorld() const { return context_; }

    uint32_t InstanceRenderPipeline::ResolveShaderMode(const scene::ssbo::InstanceTransformBatchConfig &config)
    {
        if (config.orientation == scene::ssbo::InstanceOrientationMode::FaceCameraLocalY)
            return 1u;
        if (config.size == scene::ssbo::InstanceSizeMode::FixedPixelSize)
            return 2u;
        return 0u;
    }

    bool InstanceRenderPipeline::Initialize()
    {
        if (initialized_)
            return true;

        scene::GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        if (!gc && context_)
        {
            if (auto *rc = context_->Environment().GetRenderContext())
                gc = rc->GetGraphicsContext();
        }
        if (!gc)
            return false;

        auto *rt = context_->Environment().GetRenderTarget();
        if (!rt || rt->GetViewportInfo() == nullptr)
        {
            rt = nullptr;
            // Render target may be installed later; device-side resources can still initialize.
        }

        device_ = gc->GetDevice();
        buffer_manager_ = gc->GetBufferManager();
        if (!device_ || !buffer_manager_)
            return false;

        auto *mat_mgr = gc->GetMaterialManager();
        if (!mat_mgr)
            return false;

        const scene::GeometryVertexFormat gvf = MakeInstanceQuadVertexFormat();

        // Acquire three independent shader program variants (one per supported mode).
        for (uint32_t mode = 0u; mode < 3u; ++mode)
        {
            ::hgl::mtl::MaterialRecipe recipe{};
            recipe.domain = ::hgl::mtl::MaterialDomain::VertexColor;
            recipe.recipe_name = "Instance.VertexColor";

            ::hgl::mtl::MaterialBuildRequest request{};
            request.recipe = recipe;
            request.primitive_type = graph::PrimitiveType::Triangles;
            request.geometry_vertex_format = &gvf;
            request.has_vertex_node_config_override = true;
            request.vertex_node_config_override = MakeInstanceNodeConfig(mode);

            ::hgl::mtl::PassProfileValidationDiagnostic diag{};
            if (!::hgl::mtl::ResolveScenePassProfileRequest(
                    ::hgl::mtl::PassProfileID::ForwardUnlit,
                    graph::ShaderStage::Fragment,
                    ::hgl::mtl::MakeForwardUnlitProfile(),
                    request.render_template_request, diag))
                return false;

            modes_[mode].program = mat_mgr->AcquireShaderProgram(request);
            if (!modes_[mode].program)
            {
                GLogError(u8"[InstanceRenderPipeline] shader program build failed mode=%u", mode);
                ReleaseModeResources();
                return false;
            }
        }

        auto *geometry_registry = gc->GetGeometryAssetRegistry();
        if (!geometry_registry)
        {
            ReleaseModeResources();
            return false;
        }

        // Built-in square: local XZ unit quad, +Y front.
        {
            scene::GeometryCreater creater(device_, gvf, buffer_manager_);
            if (!creater.Init("InstanceSquare", 6u)
             || !creater.WriteVAB(graph::VAN::Position, VF_V3F, kInstanceQuadPosition)
             || !creater.WriteVAB(graph::VAN::Color, VF_V4F, kInstanceQuadColor))
            {
                GLogError(u8"[InstanceRenderPipeline] 方形四边形创建失败");
                ReleaseModeResources();
                return false;
            }

            scene::Geometry *geometry = creater.Create();
            geometries_[0] = geometry ? geometry_registry->AdoptRuntimeGeometry(
                geometry, U8String(u8"runtime:InstancePipeline.Square"), "[InstanceRenderPipeline]") : nullptr;
            if (!geometries_[0])
            {
                ReleaseModeResources();
                return false;
            }
        }

        // Built-in circle: local XZ unit disc (radius 1), +Y front, 64 segments.
        {
            ValueArray<float> circle_position;
            ValueArray<float> circle_color;
            circle_position.Reserve(static_cast<int>(kCircleVertexCount * 3u));
            circle_color.Reserve(static_cast<int>(kCircleVertexCount * 4u));

            constexpr float kTwoPi = 6.28318530717958647692f;
            for (uint32_t i = 0u; i < kCircleSegments; ++i)
            {
                const float a0 = kTwoPi * static_cast<float>(i) / static_cast<float>(kCircleSegments);
                const float a1 = kTwoPi * static_cast<float>(i + 1u) / static_cast<float>(kCircleSegments);
                const float p0x = cosf(a0);
                const float p0z = sinf(a0);
                const float p1x = cosf(a1);
                const float p1z = sinf(a1);

                // Counter-clockwise around +Y: center, p1, p0.
                const float tri[9] = {
                    0.0f, 0.0f, 0.0f,
                    p1x,  0.0f, p1z,
                    p0x,  0.0f, p0z
                };
                circle_position.Add(tri, 9);
                for (uint32_t v = 0u; v < 3u; ++v)
                {
                    const float col[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
                    circle_color.Add(col, 4);
                }
            }

            scene::GeometryCreater creater(device_, gvf, buffer_manager_);
            if (!creater.Init("InstanceCircle", kCircleVertexCount)
             || !creater.WriteVAB(graph::VAN::Position, VF_V3F, circle_position.GetData())
             || !creater.WriteVAB(graph::VAN::Color, VF_V4F, circle_color.GetData()))
            {
                GLogError(u8"[InstanceRenderPipeline] 圆形图元创建失败");
                ReleaseModeResources();
                return false;
            }

            scene::Geometry *geometry = creater.Create();
            geometries_[1] = geometry ? geometry_registry->AdoptRuntimeGeometry(
                geometry, U8String(u8"runtime:InstancePipeline.Circle"), "[InstanceRenderPipeline]") : nullptr;
            if (!geometries_[1])
            {
                ReleaseModeResources();
                return false;
            }
        }

        // MeshDrawCommands table: one command row per batch; each draw pushes its own offset.
        mesh_draw_commands_ = device_->CreateSSBO(
            "ECS:Instance:MeshDrawCommands",
            static_cast<VkDeviceSize>(kMaxInstanceBatches) * sizeof(::hgl::mtl::MeshDrawCommand));
        if (!mesh_draw_commands_)
        {
            Shutdown();
            return false;
        }

        pipeline_config_ = ::hgl::mtl::MakeLineMeshConfig();
        initialized_ = true;
        return true;
    }

    void InstanceRenderPipeline::ReleaseModeResources()
    {
        scene::GraphicsContext *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        auto *mat_mgr = gc ? gc->GetMaterialManager() : nullptr;

        for (auto &mode : modes_)
        {
            if (mat_mgr && mode.program)
                mat_mgr->Release(mode.program);
            mode.program = nullptr;
            mode.pipeline = nullptr;
            mode.render_pass = nullptr;
            mode.pipeline_handle = PipelineHandle{};
        }
    }

    InstanceRenderPipeline::ModeResources *InstanceRenderPipeline::GetModeResources(uint32_t mode)
    {
        return (mode < 3u) ? &modes_[mode] : nullptr;
    }

    bool InstanceRenderPipeline::PrepareFrame()
    {
        return true;
    }

    uint32_t InstanceRenderPipeline::CreateBatch(const scene::ssbo::InstanceTransformBatchConfig &config,
                                                uint32_t capacity,
                                                const char *debug_name,
                                                bool enabled,
                                                InstancePrimitiveType primitive)
    {
        if (static_cast<uint32_t>(primitive) >= static_cast<uint32_t>(InstancePrimitiveType::Count))
        {
            GLogError(u8"[InstanceRenderPipeline] 非法图元类型 %u", static_cast<uint32_t>(primitive));
            return UINT32_MAX;
        }
        if (batches_.GetCount() >= static_cast<int>(kMaxInstanceBatches))
        {
            GLogError(u8"[InstanceRenderPipeline] 批次数超过上限 %u", kMaxInstanceBatches);
            return UINT32_MAX;
        }

        const scene::ssbo::InstanceTransformModeStatus status =
            scene::ssbo::ValidateInstanceTransformBatch(config);
        if (status != scene::ssbo::InstanceTransformModeStatus::Ok)
        {
            GLogError(u8"[InstanceRenderPipeline] 非法批次变换配置: %s",
                      scene::ssbo::GetInstanceTransformModeStatusName(status));
            return UINT32_MAX;
        }

        BatchRecord *record = batches_.Create();
        if (!record)
            return UINT32_MAX;

        if (!record->batch.Configure(config, capacity))
        {
            GLogError(u8"[InstanceRenderPipeline] InstanceBatch 配置失败");
            return UINT32_MAX;
        }

        record->name = (debug_name && debug_name[0] != '\0')
                     ? AnsiString(debug_name)
                     : AnsiString("InstanceBatch") + AnsiString::numberOf(batches_.GetCount() - 1);
        record->shader_mode = ResolveShaderMode(config);
        record->primitive = primitive;
        record->enabled = enabled;
        return static_cast<uint32_t>(batches_.GetCount() - 1);
    }

    scene::InstanceBatch *InstanceRenderPipeline::GetBatch(uint32_t index)
    {
        return (index < static_cast<uint32_t>(batches_.GetCount()))
             ? &batches_[index]->batch : nullptr;
    }

    const scene::InstanceBatch *InstanceRenderPipeline::GetBatch(uint32_t index) const
    {
        return (index < static_cast<uint32_t>(batches_.GetCount()))
             ? &batches_[index]->batch : nullptr;
    }

    InstancePrimitiveType InstanceRenderPipeline::GetBatchPrimitive(uint32_t index) const
    {
        return (index < static_cast<uint32_t>(batches_.GetCount()))
             ? batches_[index]->primitive : InstancePrimitiveType::Square;
    }

    void InstanceRenderPipeline::SetBatchEnabled(uint32_t index, bool enabled)
    {
        if (index < static_cast<uint32_t>(batches_.GetCount()))
            batches_[index]->enabled = enabled;
    }

    void InstanceRenderPipeline::RunBuild()
    {
        if (batches_.IsEmpty())
            return;

        if (!initialized_ && !Initialize())
            return;

        auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        auto *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if (!gc || !pool)
            return;

        ::hgl::mtl::MeshDrawCommand *commands = nullptr;
        vk::GPUBuffer *command_gpu = mesh_draw_commands_ ? mesh_draw_commands_->GetGPUBuffer() : nullptr;
        if (!command_gpu)
            return;

        const uint32_t active_batches = GetBatchCount();
        commands = static_cast<::hgl::mtl::MeshDrawCommand *>(
            command_gpu->Map(0, static_cast<VkDeviceSize>(kMaxInstanceBatches) * sizeof(::hgl::mtl::MeshDrawCommand)));
        if (!commands)
            return;

        bool any_visible = false;
        for (uint32_t i = 0; i < active_batches; ++i)
        {
            BatchRecord &record = *batches_[i];
            scene::InstanceBatch &batch = record.batch;
            if (!record.enabled || batch.IsEmpty())
                continue;

            scene::Geometry *geometry = geometries_[static_cast<uint32_t>(record.primitive)];
            if (!geometry)
                continue;

            const auto *pos_vab = geometry->GetVAB(graph::VertexSemantic::Position);
            const auto *color_vab = geometry->GetVAB(graph::VertexSemantic::Color);
            if (!pos_vab || !color_vab)
                continue;

            if (!batch.UploadToGPU(buffer_manager_, record.name.c_str()))
                continue;

            uint64_t instance_addr = 0u;
            if (!batch.GetGPUAddress(buffer_manager_, instance_addr))
                continue;

            const uint64_t pos_addr = device_->GetBufferDeviceAddressAligned16(pos_vab->GetVkBuffer());
            const uint64_t color_addr = device_->GetBufferDeviceAddressAligned16(color_vab->GetVkBuffer());
            const uint32_t vertex_count = static_cast<uint32_t>(geometry->GetVertexCount());

            const scene::ssbo::InstanceTransformBatchConfig &cfg = batch.GetConfig();
            ::hgl::mtl::MeshDrawParams row{};
            row.vertex_count = vertex_count;
            row.data_vertex_count = vertex_count;
            row.is_indexed = 0u;
            row.index_count = 0u;
            row.first_instance = 0u;
            row.addr_position = pos_addr;
            row.addr_color = color_addr;
            row.addr_instance_transforms = instance_addr;
            row.instance_transform_flags = (record.shader_mode == 1u ? 1u : 0u)
                                         | (record.shader_mode == 2u ? 2u : 0u);
            row.instance_reference_extent_x = cfg.reference_extent[0];
            row.instance_reference_extent_y = cfg.reference_extent[1];

            if (record.draw_param_row_id == 0u)
                record.draw_param_row_id = pool->Acquire(row);
            else if (!pool->Write(record.draw_param_row_id, row))
                continue;

            if (record.draw_param_row_id == 0u)
                continue;

            commands[i].geometry_id = record.draw_param_row_id;
            commands[i].first_instance = 0u;
            any_visible = true;
        }
        command_gpu->Unmap();

        if (!any_visible)
            return;
    }

    void InstanceRenderPipeline::Render(vk::RenderCmdBuffer *cmd)
    {
        if (!cmd || !initialized_ || batches_.IsEmpty())
            return;

        auto *rt = context_ ? context_->Environment().GetRenderTarget() : nullptr;
        vk::RenderPass *active_pass = rt ? rt->GetRenderPass() : nullptr;
        if (!active_pass || active_pass->GetColorCount() == 0)
            return;

        auto *gc = context_->Environment().GetGraphicsContext();
        if (!gc)
            return;

        auto *pool = gc->GetGlobalSSBOBufferRegistry();
        if (!pool)
            return;

        const uint32_t active_cam_row = context_->GetActiveCameraRow();
        const uint64_t addr_global = gc->GetGlobalAddressesAddress(
            scene::GlobalAddressesSlotFromCameraRow(active_cam_row));
        const uint64_t addr_world = context_->GPUResources().GetWorldAddressesAddress(
            context_->Runner().GetFrameIndex());
        vk::GPUBuffer *command_gpu = mesh_draw_commands_ ? mesh_draw_commands_->GetGPUBuffer() : nullptr;
        if (!command_gpu)
            return;

        const uint32_t active_batches = GetBatchCount();
        for (uint32_t i = 0; i < active_batches; ++i)
        {
            BatchRecord &record = *batches_[i];
            if (!record.enabled || record.batch.IsEmpty() || record.draw_param_row_id == 0u)
                continue;

            scene::Geometry *geometry = geometries_[static_cast<uint32_t>(record.primitive)];
            if (!geometry)
                continue;

            ModeResources *mode = GetModeResources(record.shader_mode);
            if (!mode || !mode->program)
                continue;

            if (mode->render_pass != active_pass)
            {
                mode->pipeline = active_pass->CreatePipeline(mode->program, pipeline_config_);
                mode->render_pass = mode->pipeline ? active_pass : nullptr;
                mode->pipeline_handle = mode->pipeline
                    ? active_pass->HandleOfPipeline(mode->pipeline) : PipelineHandle{};
            }
            if (!mode->pipeline || !mode->pipeline_handle.IsValid())
                continue;

            // Evidence gates: pipeline, geometry VABs, command table and instance buffer.
            if (!detail::RecordPipelineReadUse(cmd, mode->pipeline_handle, "instance-pipeline"))
                continue;
            if (!detail::RecordGeometryReadUses(cmd, geometry))
                continue;
            if (!detail::RecordBufferReadUse(cmd, mesh_draw_commands_->GetResourceIdentity(),
                                             "Instance:mesh_draw_commands"))
                continue;

            uint64_t instance_addr = 0u;
            if (!record.batch.GetGPUAddress(buffer_manager_, instance_addr))
                continue;
            vk::BufferBorrow instance_borrow = buffer_manager_->BorrowDeviceBuffer(
                record.batch.GetGPUBufferHandle());
            if (!instance_borrow)
                continue;
            if (!detail::RecordBufferReadUse(cmd, instance_borrow->GetResourceIdentity(),
                                             "Instance:transform_buffer"))
                continue;

            cmd->BindPipeline(mode->pipeline);
            cmd->ApplyPipelineState(pipeline_config_);

            scene::PushRootAddresses(
                cmd, device_, mode->program->GetPipelineLayout(),
                addr_global, addr_world,
                command_gpu, nullptr, nullptr, nullptr, 0,
                nullptr, nullptr, nullptr, active_cam_row,
                static_cast<VkDeviceSize>(i) * sizeof(::hgl::mtl::MeshDrawCommand));

            const uint32_t instance_count = record.batch.GetUploadedCount();
            if (instance_count == 0u)
                continue;

            // VertexPassthrough topology: up to 192 vertices per workgroup.
            const uint32_t vertex_count = static_cast<uint32_t>(geometry->GetVertexCount());
            const uint32_t groups_x = (vertex_count + 191u) / 192u;
            cmd->DrawMeshTasks(groups_x, instance_count, 1u);
        }
    }

    void InstanceRenderPipeline::Shutdown()
    {
        if (!initialized_ && modes_[0].program == nullptr && modes_[1].program == nullptr && modes_[2].program == nullptr)
            return;

        if (device_)
        {
            // Pipeline retirement is owned by RenderPass; wait for GPU completion before
            // releasing geometry/rows/programs to preserve the existing shutdown contract.
            if (!device_->WaitIdle())
            {
                shutdown_deferred_ = true;
                GLogError("[InstanceRenderPipeline] Shutdown deferred: GPU completion not proven");
                return;
            }
        }

        auto *gc = context_ ? context_->Environment().GetGraphicsContext() : nullptr;
        auto *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;

        for (int i = 0; i < batches_.GetCount(); ++i)
        {
            BatchRecord *record = batches_[i];
            if (!record)
                continue;

            if (buffer_manager_ && record->batch.HasGPUResource())
                record->batch.ReleaseGPU(buffer_manager_, "InstanceRenderPipeline shutdown");
            if (pool && record->draw_param_row_id != 0u)
                pool->ReleaseID(record->draw_param_row_id, UINT64_MAX);
        }

        batches_.ClearAndDeallocate();

        if (mesh_draw_commands_)
        {
            vk::BufferLifecycleAccess::Destroy(mesh_draw_commands_);
            mesh_draw_commands_ = nullptr;
        }

        // Runtime geometries are owned by GeometryAssetRegistry and drained by
        // its close sequence after device quiescence; only drop borrowed views.
        for (auto *&geometry : geometries_)
            geometry = nullptr;

        ReleaseModeResources();
        device_ = nullptr;
        buffer_manager_ = nullptr;
        initialized_ = false;
        shutdown_deferred_ = false;
    }
}//namespace hgl::ecs

