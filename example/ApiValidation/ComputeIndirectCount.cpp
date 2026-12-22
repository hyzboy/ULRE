// ComputeIndirectCount (Step 2)
//
// 验证内容：
// 1. 设备特性确认：drawIndirectCount 与 cmd_draw_mesh_tasks_indirect_count 就绪
// 2. GPU 写入计数：Compute Shader 计算并通过 DrawCountBuffer 写入 draw_count
// 3. GPU 管线屏障：COMPUTE_SHADER_BIT (SHADER_WRITE) -> DRAW_INDIRECT_BIT (INDIRECT_COMMAND_READ)
// 4. GPU 消费间接绘制：RenderCmdBuffer::DrawMeshTasksIndirectCount 由 GPU 计数驱动动态绘制
// 5. ECS 集成：MaterialBatch::icb_count_buffer 自动触发 Indirect Count Multi-Draw

#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/app/WorkManager.h>
#include "../Shared/ExampleBoundedRun.h"
#include<hgl/type/Smart.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/scene/assets/ShaderLibrarySource.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/color/Color.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/core/render/MaterialBatch.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/RenderSystem.h>

#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/log/Log.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<memory>
#include<cmath>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;




using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    // 材质数据行的唯一来源：一个 URI + 一个行号，材质数值全部在块文件里
    constexpr char   MATERIAL_DATA_URI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/compute_indirect_count";
    constexpr uint32 MATERIAL_DATA_ROW = 0;
}

namespace
{
    constexpr uint32_t TOTAL_CUBES = 12;

    struct CountPushConstants
    {
        uint32_t max_draws;
        float    cutoff_ratio;
        uint64_t count_addr;     // DrawCountBuffer 设备地址（BDA）
    };

    static_assert(sizeof(CountPushConstants) == 16, "CountPushConstants 布局必须与 GLSL push_constant block 一致");

    // compute 源码在 ShaderLibrary/compute/compute_indirect_count.glsl：改 shader 不用重编译示例，
    // push constant 布局仍与上面的 C++ 结构靠 static_assert 对拍。
    constexpr const char COMPUTE_COUNT_GLSL_RELATIVE_PATH[] = "compute/compute_indirect_count.glsl";

    GeometryVertexFormat CreateGizmo3DGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::Normal,   VF_V3F},
        };
        return gvf;
    }

    // ECS 渲染阶段系统：在 RenderFrameSync 阶段为每个活动 MaterialBatch 挂载 GPU count_buffer
    class GPUIndirectCountHookSystem : public RenderSystem
    {
        Buffer *count_buffer = nullptr;

    public:
        explicit GPUIndirectCountHookSystem(Buffer *cb)
            : RenderSystem("GPUIndirectCountHookSystem")
            , count_buffer(cb)
        {
            SetExecutionPhase(ExecutionPhase::RenderFrameSync);
        }

        void Update(float /*deltaTime*/) override
        {
            if (!context || !count_buffer)
                return;

            auto &cache = context->Runner().FrameCache();
            for (auto &pair : cache.materialBatches)
            {
                MaterialBatch *batch = pair.second.get();
                if (batch && !batch->items.empty() && batch->icb_mesh_tasks)
                {
                    batch->icb_count_buffer = count_buffer;
                }
            }
        }
    };
}

class ComputeIndirectCountApp : public WorkObject
{
private:
    ECSContext *ecs_context = nullptr;
    Entity     *camera_entity = nullptr;

    Geometry             *geometry = nullptr;
    ::hgl::mtl::MaterialRecipe cube_recipe{};
    PrimitiveAsset             cube_asset{};
    scene::GlobalSSBOBinding mtl_data_ssbo_accessor{};

    Buffer     *count_buffer = nullptr;          // 归 BufferManager 持有
    BufferHandle      count_buffer_handle;
    ComputePipeline  *compute_pipeline = nullptr;
    hgl::AutoDelete<ComputeCmdBuffer> compute_cmd;
    hgl::render::vulkan::Queue      *compute_queue    = nullptr;

    ulre_example::BoundedRun bounded_run_{"CIC"};

    const bool IsDestroy() const override
    {
        return bounded_run_.ShouldExit() || WorkObject::IsDestroy();
    }

    float    anim_time        = 0.0f;
    uint32_t tick_frame_count = 0;

private:

    bool CreateCubeGeometry()
    {
        using namespace inline_geometry;

        auto *device = GetDevice();
        if (!device)
            return false;

        const GeometryVertexFormat geometry_vertex_format = CreateGizmo3DGeometryVertexFormat();
        geometry = GetGeometry("geo:builtin:cube", &geometry_vertex_format);
        if (!geometry)
            return false;

        return true;
    }

    bool InitMISSBO()
    {
        return GetMaterialDataBinding(MATERIAL_DATA_URI, MATERIAL_DATA_ROW, mtl_data_ssbo_accessor);
    }

    bool InitECSScene()
    {
        ecs_context = GetECSContext();
        if (!ecs_context)
            return false;

        const ::hgl::mtl::MaterialRecipe *loaded_recipe =
            GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/ApiValidation/ComputeIndirectCount.CubeMaterial");
        if (!loaded_recipe)
            return false;
        cube_recipe = *loaded_recipe;
        if (!(mtl_data_ssbo_accessor).IsValid())
            return false;

        cube_asset = PrimitiveAsset(geometry, &cube_recipe, PrimitiveType::Triangles);

        // 创建一排 12 个立方体，沿 X 轴分布
        for (uint32_t i = 0; i < TOTAL_CUBES; ++i)
        {
            auto *e = ecs_context->CreateEntity<Entity>(("Cube_" + AnsiString::numberOf(i)).c_str());

            auto transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(e->GetEntityID(), Mobility::Static));
            const float x = (static_cast<float>(i) - static_cast<float>(TOTAL_CUBES - 1) * 0.5f) * 2.2f;
            transform.SetLocalPosition(glm::vec3(x, 0.0f, 0.0f));
            transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            transform.SetLocalScale(glm::vec3(0.9f));
            transform.SetMobility(Mobility::Static);

            auto prim = e->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(e);
            hgl::ecs::MaterialData *material_data_comp = e->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(e);
            prim->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(prim->GetOwnerID())->SetPrimitiveAsset(&cube_asset);
            MaterialData::MaterialDataAuthoringResource named_struct{};
            named_struct = mtl_data_ssbo_accessor;
            material_data_comp->SetDataResource(named_struct);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删
        }

        return true;
    }

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        // 相机 = **世界级资源**：经世界访问器创建/取回（实体只是宿主），不直取组件
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);

        camera->control_mode  = CameraControlMode::ViewModel;
        camera->target        = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance      = 22.0f;
        camera->yaw           = 0.0f;
        camera->pitch         = -25.0f;
        camera->is_main_camera= true;
        camera->matrix_dirty  = true;

        camera->viewport_info = GetViewportInfo();

        return true;
    }

    bool CreateComputeResources(Device *dev)
    {
        // 1. 创建 DrawCountBuffer（INDIRECT|STORAGE|TRANSFER_DST, CPUVisible）
        count_buffer = dev->CreateDrawCountBuffer("ComputeIndirectCount.CountBuffer", 1, BufferAllocPolicy::CPUVisible);
        if (!count_buffer)
        {
            GLogError(u8"[ComputeIndirectCount] Failed to create count buffer");
            return false;
        }

        // 业务层不拥有受管缓冲：登记进 BufferManager，关闭时按句柄释放。
        BufferManager *buffers = GetManager<BufferManager>();
        count_buffer_handle = buffers ? buffers->RegisterDeviceBuffer(count_buffer) : BufferHandle();
        if (!count_buffer_handle.IsValid())
        {
            GLogError(u8"[ComputeIndirectCount] count buffer 登记失败（所有权仍在创建方）");
            return false;
        }

        // 2. 创建 Compute Pipeline（用户数据走 BDA：push constant 下发 count_buffer 地址）
        GraphicsContext *gc = GetGraphicsContext();
        if (!gc || !gc->GetMaterialManager())
            return false;

        const AnsiString compute_glsl =
            ::hgl::scene::assets::LoadShaderLibrarySourceText(COMPUTE_COUNT_GLSL_RELATIVE_PATH);
        if (compute_glsl.IsEmpty())
            return false;

        compute_pipeline = gc->GetMaterialManager()->CreateComputePipeline(
            "ComputeIndirectCount.Pipeline",
            compute_glsl,
            sizeof(CountPushConstants)
        );

        if (!compute_pipeline)
        {
            GLogError(u8"[ComputeIndirectCount] Failed to create compute pipeline");
            return false;
        }

        // 4. 命令与队列
        compute_cmd   = dev->CreateComputeCommandBuffer("ComputeIndirectCount.Cmd");
        compute_queue = dev->CreateQueue("ComputeIndirectCount.Queue");

        return compute_cmd && compute_queue;
    }

public:

    /// 设备静默后、WorkObject 析构前按句柄交回受管缓冲。
    bool ReleaseOwnedTrees(hgl::AnsiString &io_reason) override
    {
        if (!count_buffer_handle.IsValid())
            return true;

        BufferManager *buffers = GetManager<BufferManager>();
        if (!buffers)
        {
            io_reason = "BufferManager unavailable";
            return false;
        }

        if (buffers->ReleaseDeviceBuffer(count_buffer_handle) == BufferReleaseStatus::Failed)
        {
            io_reason = "count buffer release rejected";
            return false;
        }

        count_buffer_handle = BufferHandle();
        count_buffer        = nullptr;
        return true;
    }

    bool Init() override
    {
        auto *dev = GetDevice();
        if (!dev)
            return false;

        // 验证 Step 2 基础设施：drawIndirectCount 必须被驱动支持并由引擎启用
        if (!dev->SupportDrawIndirectCount())
        {
            GLogError(u8"[ComputeIndirectCount] FATAL: Device does not support DrawIndirectCount or cmd_draw_mesh_tasks_indirect_count is null!");
            return false;
        }

        GLogInfo(u8"[ComputeIndirectCount] Step 2 Hardware Support Confirmed: DrawIndirectCount is ENABLED!");

        if (!CreateCubeGeometry()) return false;
        if (!InitMISSBO())         return false;
        if (!InitECSScene())       return false;
        if (!InitCamera())         return false;
        if (!CreateComputeResources(dev)) return false;

        // 注册 ECS 挂载系统
        ecs_context->RegisterSystem<GPUIndirectCountHookSystem>(count_buffer);

        GLogInfo(u8"[ComputeIndirectCount] Init completed successfully. 12 cubes ready for GPU-Driven Indirect Count!");
        return true;
    }

    void Tick(double delta_time) override
    {
        bounded_run_.TickFrame();
        Device *dev = GetDevice();
        if (!dev)
            return;

        anim_time += static_cast<float>(delta_time);

        // 动态计算剔除比例（0.0 ~ 1.0 连续平滑周期变化）
        const float cutoff_ratio = 0.5f + 0.5f * std::sin(anim_time * 2.0f);
        const uint32_t expected_count = static_cast<uint32_t>(std::round(float(TOTAL_CUBES) * cutoff_ratio));

        // 1. Compute Shader 分派：在 GPU 写入 count_buffer（地址经 push constant 下发）
        CountPushConstants pc{TOTAL_CUBES, cutoff_ratio, dev->GetBufferDeviceAddressAligned16(count_buffer->GetBuffer())};

        if (pc.count_addr == 0)
        {
            GLogError(u8"[ComputeIndirectCount] count_buffer 设备地址无效（BDA 16B 对齐承诺失败）");
            return;
        }

        compute_cmd->Begin();
        compute_cmd->BindPipeline(compute_pipeline);
        compute_cmd->PushConstants(compute_pipeline->GetPipelineLayout(), &pc, sizeof(pc));
        compute_cmd->Dispatch(1, 1, 1);

        // 2. 管线内存屏障：确保 Compute Shader 写入完成，对后续 Indirect Command 读取完全可见
        compute_cmd->BufferMemoryBarrier2(
            count_buffer->GetBuffer(),
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
            VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_INDIRECT_COMMAND_READ_BIT
        );

        compute_cmd->End();

        compute_queue->Submit(compute_cmd, nullptr, 0, nullptr, 0);
        compute_queue->WaitLastSubmitFence();

        // 3. CPU 读回验证：确认 GPU 计算并写入的数值 100% 正确
        uint32_t gpu_written_count = 0;
        void *ptr = count_buffer->GetGPUBuffer()->Map(0, sizeof(uint32_t));
        if (ptr)
        {
            gpu_written_count = *reinterpret_cast<uint32_t *>(ptr);
            count_buffer->GetGPUBuffer()->Unmap();
        }

        ++tick_frame_count;
        if (tick_frame_count % 60 == 1)
        {
            if (gpu_written_count == expected_count)
            {
                GLogInfo(u8"[ComputeIndirectCount] PASS: GPU-driven count=%u/%u (cutoff=%.2f) successfully verified & dispatched to DrawMeshTasksIndirectCount!",
                         gpu_written_count, TOTAL_CUBES, cutoff_ratio);
            }
            else
            {
                GLogError(u8"[ComputeIndirectCount] MISMATCH: GPU count=%u expected=%u",
                          gpu_written_count, expected_count);
            }
        }

        // 4. 调用基类 Tick，执行 ECS 帧渲染
        // GPUIndirectCountHookSystem 在 RenderFrameSync 挂载 count_buffer
        // PipelineMaterialRenderer::ProcIndirectRender 进而执行 DrawMeshTasksIndirectCount
        WorkObject::Tick(delta_time);
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<ComputeIndirectCountApp>(OS_TEXT("Compute Indirect Count (Step 2)"), argc, argv);
}
