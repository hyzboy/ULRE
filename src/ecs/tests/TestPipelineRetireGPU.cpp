/**
 * rh11-gpu-pipeline：图形管线凭据退役的真机验收。
 *
 * 证明什么（全部在真实 VkDevice 上，经生产入口建出真实 VkPipeline）：
 *   · 生产材质链（领域后端 + GLSL 现编 + pass-profile 选择 → AcquireShaderProgram
 *     → RenderPass::CreatePipeline）建出的管线有存活身份，且跨通道身份隔离。
 *   · `RenderPass::RetirePipeline` 的 fail-closed 负例：无效句柄拒绝、有活动 CPU
 *     借用时拒绝（借用的延迟收割归 ReleasePipeline/DrainDeferredPipelines 独占）。
 *   · 在飞受理：身份当场失效、通道存活数归零、退役记录恰好一条，但 `Pipeline`
 *     包装对象**不销毁**——以设备跟踪对象数（物理 VkPipeline 是否已销毁）为判据。
 *   · 无预言机时泵不动（fail-closed 保留），记录与物理对象都还在。
 *   · 提交被证明完成后，通道级 / 管理器级 / 设备级三种泵各恰好释放一条，
 *     物理对象数回落到建管线之前的水平（销毁恰好一次）。
 *   · 生产帧泵 `GraphicsContext::PumpAssetRetirement` 能驱动同一条链。
 *   · 关闭期收敛：已证明完成但未及泵动的退役记录，由 `GraphicsContext::Close`
 *     的资产侧收敛泵在模块销毁之前兑现，不留到 `vkDestroyDevice`。
 *   · 全程 0 Validation Error；设备终态关闭后被跟踪对象数为 0。
 *
 * 不声称什么（与 TestGeometryRetireGPU 同口径的诚实边界）：
 *   · **不做真实 graphics draw**。本探针不建离屏渲染目标、不 BeginRendering、
 *     不 vkCmdBindPipeline / 不绘制。在飞窗口由同一队列上的大块 `vkCmdFillBuffer`
 *     制造，凭据是真实提交凭据，但 GPU 并未执行这根管线。因此本节点证明的是
 *     「凭据 → 保活 → 证明 → 销毁」这条退役证据链，不是管线的 GPU 执行正确性。
 *   · **不新增生产接线**。实读确认 `RenderPass::RetirePipeline` / `ReleasePipeline`
 *     在生产代码中零调用点：图形管线当前是通道生命周期缓存，随 RenderPass 销毁。
 *     这与同族的 `ShaderProgramManager::RetireShaderProgram` 现状同构（compute
 *     管线是唯一已接入凭证簿派发的一类）。本节点只验证 rh7-pass-retire 建成的
 *     机制在真机上成立，接线与否属设计决策，记录在案不在此处改变。
 *   · 发行形态（ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）无编译器，建不出真管线，
 *     整个探针不编入，按跳过处理。
 *
 * 运行要求：工作目录必须为仓库根（GLSL 物理根与编译器插件加载都依赖它）。
 * 无 Vulkan 设备/窗口时自行跳过，与其余 GPU 测试同口径；设备一旦就位，
 * 其后任何失败一律判红，不再折算成跳过。
 */

#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/scene/module/RenderPassManager.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include <hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include <hgl/ecs/core/render/ShaderProgramPipelineKey.h>
#include <hgl/ecs/core/render/PrimitiveRenderItem.h>
#include <hgl/ecs/core/render/RenderFrameCache.h>
#include <hgl/ecs/core/render/MaterialBatch.h>
#include <hgl/ecs/support/pipeline/MaterialBatchPlanCache.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/scene/vulkan/assets/MaterialRecipeRegistry.h>
#include <hgl/mtl/PipelineConfig.h>
#include <hgl/ShaderCompilerAPI.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/Smart.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/VKObjectNameBuilder.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKRenderPass.h>
#include <hgl/render/vulkan/VKRenderAttachmentInfo.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/Buffer.h>

#include "TestVKValidationCount.h"

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
namespace hgl::mtl
{
    // 领域构建后端显式接线（定义在 ULRE.ShaderProgramBuild）。与 AppFramework 同款
    // 前向声明：探针自行安装/复原，不依赖框架生命周期钩子。
    void InstallDomainShaderBuildBackend();
    void UninstallDomainShaderBuildBackend();
}
#endif

using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    class ReplayItem : public hgl::ecs::PrimitiveRenderItem
    {
        hgl::ecs::MaterialRuntimePipelineTable &table;
        RenderPassManager *manager;
        ShaderProgram *program;
    public:
        ReplayItem(hgl::ecs::EntityID id, hgl::ecs::MaterialRuntimePipelineTable &t,
                   RenderPassManager *m, ShaderProgram *p)
            : PrimitiveRenderItem(id, hgl::ecs::TransformAccessor{}), table(t), manager(m), program(p) {}

        ShaderProgram *GetShaderProgram() const override { return program; }
        Pipeline *GetPipeline(RenderPass *pass) const override
        {
            pipeline_borrow = table.Borrow(entity_id, pass, manager);
            return pipeline_borrow.Get();
        }
        ::hgl::mtl::MaterialPipelineConfig GetPipelineConfig(RenderPass *pass) const override
        {
            return table.GetConfig(entity_id, pass);
        }
        Pipeline *GetDepthPrepassPipeline(RenderPass *pass) const override
        {
            depth_pipeline_borrow = table.BorrowDepthPrepassPipeline(entity_id, pass, manager);
            return depth_pipeline_borrow.Get();
        }
        RenderPassHandle GetDepthPrepassPassHandle(RenderPass *pass) const override
        {
            return table.GetDepthPrepassPassHandle(entity_id, pass);
        }
        ShaderProgram *GetDepthPrepassProgram(RenderPass *pass) const override
        {
            return table.GetDepthPrepassProgram(entity_id, pass);
        }
        hgl::ecs::MaterialDepthPrepassRole GetDepthPrepassRole(RenderPass *pass) const override
        {
            return table.GetDepthPrepassRole(entity_id, pass);
        }
    };

    void CheckBatchReplay(hgl::ecs::MaterialRuntimePipelineTable &table,
                          hgl::ecs::EntityID entity, RenderPassManager *manager,
                          RenderPass *pass, ShaderProgram *program,
                          const hgl::ecs::ShaderProgramPipelineKey &key)
    {
        using namespace hgl::ecs;
        RenderFrameCache frame;
        ManagedArray<ReplayItem> items;
        ReplayItem *item = items.Create(entity, table, manager, program);
        frame.renderItems.reserve(1);
        frame.renderItems.emplace_back(items.DetachAt(0));
        MaterialBatchPlanCache plans;
        MaterialBatchPlanCache::Slot *slot = plans.Acquire(pass);
        PrimitiveTopologyLedger ledger;
        uint32_t visible = 0;
        const uint64_t signature = plans.ComputeSignature(frame, visible);

        ValueArray<MaterialBatchPlanCache::CachedBatchPlan> batches;
        MaterialBatchPlanCache::CachedBatchPlan batch;
        batch.key = key;
        batch.item_count = 1;
        batches.Add(batch);
        ValueArray<uint32_t> assignments;
        assignments.Add(0);
        plans.Store(*slot, ledger.GetTopologyRevision(),
                    ledger.GetDynamicFactRevision(DynamicFactChange::MaterialContent),
                    signature, visible, static_cast<decltype(batches) &&>(batches),
                    static_cast<decltype(assignments) &&>(assignments));
        Check(plans.TryReplay(frame, *slot, *pass, manager, ledger, nullptr, nullptr, nullptr),
              "有效主管线及独立深度管线必须可重放");
        auto *replayed = frame.materialBatches.GetValuePointer(key);
        Check(replayed && *replayed && (*replayed)->items.GetCount() == 1
                  && (*replayed)->items[0] == item,
              "重放必须将图元加入匹配的批次");
        frame.materialBatches.Clear();

        auto changed_config = key.pipeline_config;
        changed_config.depth_write = !changed_config.depth_write;
        table.Set(entity, pass, manager, key.pipeline, changed_config, 0, program);
        Check(!plans.TryReplay(frame, *slot, *pass, manager, ledger, nullptr, nullptr, nullptr)
                  && frame.materialBatches.GetCount() == 0,
              "当前动态渲染状态变化时不得重放旧批键");
        table.Set(entity, pass, manager, key.pipeline, key.pipeline_config, 0, program);
        ValueArray<MaterialBatchPlanCache::CachedBatchPlan> restored_batches;
        restored_batches.Add(batch);
        ValueArray<uint32_t> restored_assignments;
        restored_assignments.Add(0);
        plans.Store(*slot, ledger.GetTopologyRevision(),
                    ledger.GetDynamicFactRevision(DynamicFactChange::MaterialContent),
                    signature, visible, static_cast<decltype(restored_batches) &&>(restored_batches),
                    static_cast<decltype(restored_assignments) &&>(restored_assignments));

        auto depth_pass = manager->BorrowRenderPass(key.depth_prepass_pass_handle);
        table.SetDepthPrepass(entity, pass, manager, key.depth_prepass_role,
                              pass, key.depth_prepass_pass_handle, key.depth_prepass_pipeline,
                              key.depth_prepass_program, key.pipeline_config);
        Check(!plans.TryReplay(frame, *slot, *pass, manager, ledger, nullptr, nullptr, nullptr)
                  && frame.materialBatches.GetCount() == 0,
              "当前图元的深度管线身份不匹配时不得重放或生成批次");
        table.SetDepthPrepass(entity, pass, manager, key.depth_prepass_role,
                              depth_pass.Get(), key.depth_prepass_pass_handle,
                              key.depth_prepass_pipeline, key.depth_prepass_program,
                              key.pipeline_config);

        ValueArray<MaterialBatchPlanCache::CachedBatchPlan> skipped_batches;
        skipped_batches.Add(batch);
        ValueArray<uint32_t> skipped;
        skipped.Add(MaterialBatchPlanCache::kNoPlanBatch);
        plans.Store(*slot, ledger.GetTopologyRevision(),
                    ledger.GetDynamicFactRevision(DynamicFactChange::MaterialContent),
                    signature, visible, static_cast<decltype(skipped_batches) &&>(skipped_batches),
                    static_cast<decltype(skipped) &&>(skipped));
        Check(!plans.TryReplay(frame, *slot, *pass, manager, ledger, nullptr, nullptr, nullptr)
                  && frame.materialBatches.GetCount() == 0,
              "先前未入批的图元必须重新解析且不得生成半成品批次");
    }

    constexpr VkDeviceSize kFillBytes  = VkDeviceSize(128) * 1024 * 1024;
    constexpr uint32       kFillRounds = 8;

    struct Probe
    {
        Window                                          *win        = nullptr;
        Instance                                  *inst       = nullptr;
        Device                                    *device     = nullptr;
        hgl::render::vulkan::Queue                                     *obs_queue  = nullptr;
        vk_validation_test::ValidationCountOut          *validation = nullptr;
        uint32_t                                         validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestPipelineRetireGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestPipelineRetireGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            obs_queue = device->CreateQueue(ObjectNameBuilder("PipeRetireObsQueue"), 4);
            return obs_queue != nullptr;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
                device->WaitIdle();

            if (obs_queue)
            {
                delete obs_queue;
                obs_queue = nullptr;
            }

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功");
                Check(device->GetTrackedObjectCount() == 0, "设备关闭后不得残留被跟踪对象");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }
            if (inst)
            {
                if (validation)
                    validation_errors = validation->TotalErrors();
                delete inst;
                inst = nullptr;
            }
            if (win)
            {
                delete win;
                win = nullptr;
            }
        }
    };

    bool WaitProven(hgl::render::vulkan::Queue &queue, const GpuSubmissionToken &token)
    {
        if (!token.IsValid())
            return false;
        for (int i = 0; i < 500; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.01);
        }
        return false;
    }

#if ULRE_ENABLE_SHADER_PROGRAM_BUILD

    /// 在飞窗口：同一队列上重复填充 128 MiB 设备缓冲，制造毫秒级的 Pending 区间。
    /// 返回有效凭据；调用方负责 delete fill 与 cmd（cmd 必须在证明完成之后才删）。
    struct InflightWindow
    {
        Buffer     *fill = nullptr;
        RenderCmdBuffer  *cmd  = nullptr;
        GpuSubmissionToken token;

        /// 窗口自身（VkBuffer / VkDeviceMemory / 命令缓冲）同样是被跟踪对象，故「物理管线
        /// 是否仍在」的基线必须取在窗口建好之后、受理之前，不能用建管线时的计数。
        size_t objs_open = 0;

        bool Open(Probe &p)
        {
            fill = p.device->CreateBuffer(ObjectNameBuilder("PipeRetireFill"),
                                          VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                          kFillBytes, kFillBytes, nullptr,
                                          BufferAllocPolicy::GPUDeviceLocal);
            if (!Check(fill != nullptr, "在飞窗口的大块填充缓冲必须创建成功"))
                return false;

            cmd = p.device->CreateRenderCommandBuffer(ObjectNameBuilder("PipeRetireInflightCmd"));
            if (!Check(cmd != nullptr, "在飞命令缓冲必须创建成功"))
                return false;

            const VkCommandBuffer cb = VkCommandBuffer(*cmd);
            if (!Check(cmd->Begin(), "在飞命令缓冲必须可开始录制"))
                return false;
            for (uint32 i = 0; i < kFillRounds; ++i)
                vkCmdFillBuffer(cb, fill->GetBuffer(), 0, kFillBytes, 0x5A5A5A5Au);
            if (!Check(cmd->End(), "在飞命令缓冲必须可结束录制"))
                return false;

            const SubmitResult res = p.obs_queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
            if (!Check(res.IsSubmitted(), "在飞提交必须成功"))
                return false;
            token = res.token;
            if (!Check(token.IsValid(), "在飞提交必须产出有效凭据"))
                return false;

            DeviceQueueCompletionOracle oracle(p.obs_queue);
            if (!Check(oracle.Query(token) == SubmissionCompletion::Pending,
                       "大块填充仍在飞时凭据必须判 Pending"))
                return false;

            objs_open = p.device->GetTrackedObjectCount();
            return true;
        }

        /// 在飞期间不得释放命令缓冲（VUID-vkFreeCommandBuffers-pCommandBuffers-00047）。
        void Close(Probe &p, const bool proven)
        {
            if (!proven)
                p.device->WaitIdle();
            if (cmd) { delete cmd; cmd = nullptr; }
            if (fill) { BufferLifecycleAccess::Destroy(fill); fill = nullptr; }
        }
    };

    /// 生产材质链建出的真管线。Build 失败时已自行收尾，调用方无需再 Cleanup。
    struct PipelineFixture
    {
        ShaderProgram *program    = nullptr;
        RenderPass    *pass       = nullptr;
        Pipeline      *pipeline   = nullptr;
        PipelineHandle ph;
        bool           compiler_up = false;
        bool           backend_up  = false;
        size_t         objs_before = 0;   ///< 建管线之前的设备跟踪对象数
        size_t         objs_after  = 0;   ///< 建管线之后的设备跟踪对象数

        void Cleanup(RenderPassManager *rpm, ShaderProgramManager *spm)
        {
            if (pass && rpm)
            {
                rpm->ReleaseRenderPass(rpm->HandleOf(pass));
                rpm->DrainDeferredDestroy();
                pass = nullptr;
            }
            if (program && spm) { spm->Release(program); program = nullptr; }
            if (backend_up) { ::hgl::mtl::UninstallDomainShaderBuildBackend(); backend_up = false; }
            if (compiler_up) { CloseShaderCompiler(); compiler_up = false; }
            pipeline = nullptr;
        }

        bool Build(GraphicsContext &gc, Device &device)
        {
            RenderPassManager    *rpm = gc.GetRenderPassManager();
            ShaderProgramManager *spm = gc.GetMaterialManager();
            if (!Check(rpm != nullptr && spm != nullptr, "通道管理器与材质管理器必须就绪"))
                return false;

            compiler_up = InitShaderCompiler();
            if (!Check(compiler_up, "GLSLCompiler 插件必须可加载（失败即缺陷，不算环境跳过）"))
            {
                Cleanup(rpm, spm);
                return false;
            }
            ::hgl::mtl::InstallDomainShaderBuildBackend();
            backend_up = true;

            ::hgl::mtl::MaterialRecipe recipe;
            recipe.domain = ::hgl::mtl::MaterialDomain::UnlitSolid;
            ::hgl::mtl::NormalizeRecipe(recipe);

            const GeometryVertexFormat gvf = GetStandardGeometryVertexFormat();

            ::hgl::mtl::MaterialBuildRequest request;
            request.recipe                 = recipe;
            request.primitive_type         = PrimitiveType::Triangles;
            request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
            request.shader_program_purpose = ::hgl::mtl::ShaderProgramPurpose::ForwardColor;

            ::hgl::mtl::ResolvedMaterial definition{};
            if (!Check(::hgl::mtl::ResolveMaterialFromRecipe(recipe, definition),
                       "UnlitSolid 配方必须可解析（领域契约编译期内建，失败即缺陷）"))
            {
                Cleanup(rpm, spm);
                return false;
            }
            if (!Check(SelectCurrentScenePassProfileRequest(definition, request, request.render_template_request),
                       "ForwardColor pass-profile 选择必须成功（失败即缺陷）"))
            {
                Cleanup(rpm, spm);
                return false;
            }

            program = spm->AcquireShaderProgram(request);
            if (!Check(program != nullptr, "真机必须能现编出 UnlitSolid ShaderProgram（失败即缺陷）"))
            {
                Cleanup(rpm, spm);
                return false;
            }

            RenderAttachmentInfo rbi(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT);
            pass = rpm->AcquireRenderPass(&rbi);
            if (!Check(pass != nullptr, "真机必须能建 R8G8B8A8+D32 颜色通道（失败即缺陷）"))
            {
                Cleanup(rpm, spm);
                return false;
            }

            objs_before = device.GetTrackedObjectCount();

            ::hgl::mtl::MaterialPipelineConfig config;
            pipeline = pass->CreatePipeline(program, config);
            if (!Check(pipeline != nullptr, "真机必须能由 ShaderProgram 建出管线（失败即缺陷）"))
            {
                Cleanup(rpm, spm);
                return false;
            }

            objs_after = device.GetTrackedObjectCount();
            Check(objs_after > objs_before, "建管线必须让设备跟踪对象数上升（物理 VkPipeline 已创建）");

            ph = pass->HandleOfPipeline(pipeline);
            if (!Check(ph.IsValid() && pass->ResolvePipeline(ph) == pipeline,
                       "真机管线必须有存活身份且可解析回原指针"))
            {
                Cleanup(rpm, spm);
                return false;
            }
            Check(pass->GetPipelineLiveCount() == 1, "真机通道管线存活数必须为 1");
            Check(pass->IsPipelineCurrent(ph, pipeline), "真机管线 IsPipelineCurrent 必须命中");
            Check(pass->PendingPipelineRetirementCount() == 0, "新建通道不得有在飞退役记录");
            return true;
        }
    };

    void TestDepthPrepassProgramBorrowOwnership(
        PipelineFixture &fx, RenderPassManager *rpm, ShaderProgramManager *spm)
    {
        if (!Check(fx.program && fx.pass && fx.pipeline && rpm && spm,
                   "深度预通道借用测试前置对象必须就绪"))
            return;

        const ShaderProgramHandle program_handle =
            spm->HandleOfShaderProgram(fx.program);
        const RenderPassHandle pass_handle = rpm->HandleOf(fx.pass);
        hgl::ecs::MaterialRuntimePipelineTable table;
        hgl::ecs::EntityID first_entity{};
        first_entity.index = 0xD03u;
        first_entity.generation = 1u;
        hgl::ecs::EntityID second_entity{};
        second_entity.index = 0xD04u;
        second_entity.generation = 1u;

        for (uint32_t group = 0; group < 4; ++group)
        {
            ShaderProgram *borrowed = spm->GetShaderProgram(program_handle);
            Check(borrowed == fx.program, "深度预通道必须取得独立 program 借用");
            table.SetDepthPrepass(
                first_entity, fx.pass, rpm,
                hgl::ecs::MaterialDepthPrepassRole::AlphaTestDepth,
                fx.pass, pass_handle, nullptr, borrowed, {}, group, spm);
        }

        for (uint32_t group = 0; group < 4; ++group)
        {
            ShaderProgram *borrowed = spm->GetShaderProgram(program_handle);
            Check(borrowed == fx.program, "第二实体也必须取得独立 program 借用");
            table.SetDepthPrepass(
                second_entity, fx.pass, rpm,
                hgl::ecs::MaterialDepthPrepassRole::AlphaTestDepth,
                fx.pass, pass_handle, nullptr, borrowed, {}, group, spm);
        }

        // 替换已拥有的条目时必须立即归还旧借用。
        ShaderProgram *replacement = spm->GetShaderProgram(program_handle);
        Check(replacement == fx.program, "替换条目必须先取得新借用");
        table.SetDepthPrepass(
            first_entity, fx.pass, rpm,
            hgl::ecs::MaterialDepthPrepassRole::AlphaTestDepth,
            fx.pass, pass_handle, nullptr, replacement, {}, 0u, spm);

        table.Clear(first_entity);
        table.ClearAll();
        Check(spm->IsShaderProgramAlive(program_handle),
              "清理预通道借用后夹具自身借用仍须有效");

        fx.Cleanup(rpm, spm);
        if (auto *retire_book = spm->GetCredentialRetireBook())
        {
            bool parked = false;
            const auto &requests = retire_book->ShaderProgramRequests();
            for (int i = 0; i < requests.GetCount(); ++i)
                parked = parked || requests[i] == program_handle;
            Check(parked,
                  "最后一个 program 借用归还后必须进入凭据退役簿");
        }
        else
            Check(!spm->IsShaderProgramAlive(program_handle),
                  "没有凭据退役簿时最后一个借用归还必须关闭身份");
    }

    /// C03 用途证据门（c03-shader-pipeline-evidence-gate）。
    ///
    /// 钉住三件事：
    ///   · 建管线处已声明覆盖完整 ⇒ 无用途时判 `Empty`，而不是 `Unindexed`；
    ///   · 有一条已登记的 Read 用途 ⇒ 判 `Pending`，`ReleasePipeline` 必须拒绝，
    ///     且拒绝不得改变身份/存活数/退役队列；
    ///   · 所有者确认丢弃 ⇒ 用途收口 ⇒ 放行退休。
    void TestPipelineUseEvidenceGate(Probe &p, RenderPassManager *rpm, ShaderProgram *program)
    {
        if (!Check(rpm != nullptr && program != nullptr && p.device != nullptr,
                   "C03 前置：通道管理器/程序/设备必须就绪"))
            return;

        DeviceRuntimeState *const attr = p.device->GetDevAttr();
        if (!Check(attr != nullptr, "C03 前置：设备属性必须可用"))
            return;

        // 必须用**与夹具不同**的通道形态：同形态会被 RenderPassManager 复用成同一个
        // 通道（连带复用 memo 里的管线），那就不是在测「退休证据门」而是把夹具的
        // 活管线提前放掉。
        RenderPass *const pass = rpm->AcquireDepthOnlyRenderPass(VK_FORMAT_D32_SFLOAT);
        if (!Check(pass != nullptr, "C03 前置：证据门通道必须可建"))
            return;

        const RenderPassHandle pass_handle = rpm->HandleOf(pass);

        ::hgl::mtl::MaterialPipelineConfig config;
        Pipeline *const pl = pass->CreatePipeline(program, config);
        const PipelineHandle handle = pl ? pass->HandleOfPipeline(pl) : PipelineHandle();

        if (!Check(pl != nullptr && handle.IsValid(), "C03 前置：证据门管线必须有身份"))
        {
            rpm->ReleaseRenderPass(pass_handle);
            return;
        }

        const ResourceIdentity identity = MakeResourceIdentity(handle);
        Check(IsUsableResourceIdentity(identity), "C03 管线本体身份必须可用于证据查询");

        // 租约先声明：`set` 绑定裸指针，必须比它活得久。
        ResourceUseIndexAccess index_access(attr->AcquireUseIndexForRetirement());

        ResourceUseIndex *const index = index_access.Get();
        if (!Check(index != nullptr, "C03 前置：用途索引必须可访问"))
        {
            rpm->ReleaseRenderPass(pass_handle);
            return;
        }

        {
            UseIndexReport report;
            const UseIndexVerdict verdict = index->Query(identity, report);
            Check(UseIndexVerdict::Empty == verdict,
                  "C03 覆盖完整且无用途时必须判 Empty（Unindexed 说明建管线处未声明覆盖）");
        }

        // ① 登记一条在飞用途 ⇒ Pending ⇒ 必须拒绝退休。
        {
            ResourceUseSet    set;
            UseSetReservation reservation;
            CommandOwner      owner{};

            owner.id         = 0xC03C0DEu;
            owner.generation = 1;

            if (!Check(set.Open(owner, 8u, true, "c03-pipeline-gate"), "C03 用途集合必须可打开"))
            {
                rpm->ReleaseRenderPass(pass_handle);
                return;
            }

            set.BindUseIndex(index);
            Check(set.BeginRecording().Ok(), "C03 必须进入录制");

            ResourceLease lease;
            lease.Clear();
            Check(set.AddUse(identity, ResourceUsage::Read, lease).Ok(),
                  "C03 管线用途必须登记到索引");

            UseIndexReport probe_report;
            Check(UseIndexVerdict::Pending == index->Query(identity, probe_report),
                  "C03 有在飞用途必须判 Pending");

            const uint32 live_before = pass->GetPipelineLiveCount();
            const uint32 pending_before = pass->PendingPipelineRetirementCount();

            Check(!pass->ReleasePipeline(handle), "C03 有在飞用途的管线必须拒绝退休");
            Check(pass->ResolvePipeline(handle) == pl, "C03 拒绝后管线身份必须仍然有效");
            Check(pass->GetPipelineLiveCount() == live_before, "C03 拒绝不得改变存活数");
            Check(pass->PendingPipelineRetirementCount() == pending_before,
                  "C03 拒绝不得产生退役记录");

            // ② 所有者确认丢弃 ⇒ 用途收口。
            Check(set.RequestDiscard("c03-pipeline-discard").Ok(), "C03 丢弃请求必须受理");
            Check(set.ConfirmDiscard(owner, "c03-pipeline-discard").Ok(),
                  "C03 丢弃必须由所有者确认");

            UseIndexReport after_report;
            const UseIndexVerdict after = index->Query(identity, after_report);
            Check(UseIndexVerdict::Empty == after || UseIndexVerdict::Complete == after,
                  "C03 丢弃后裁决必须落回 Empty/Complete");

            // ③ 用途收口后必须放行。
            Check(pass->ReleasePipeline(handle), "C03 用途收口后必须放行退休");
            Check(pass->ResolvePipeline(handle) == nullptr, "C03 放行后身份必须失效");
            Check(pass->GetPipelineLiveCount() == live_before - 1, "C03 放行后存活数必须回落");
        }

        index_access.Reset();
        rpm->ReleaseRenderPass(pass_handle);
        rpm->DrainDeferredDestroy();
    }

    /// 受理在飞退役并核对「身份失效但物理对象仍在」这一组不变量。
    bool AcceptInflight(Probe &p, PipelineFixture &fx, InflightWindow &window)
    {
        if (!window.Open(p))
            return false;

        if (!Check(fx.pass->RetirePipeline(fx.ph, window.token, "gpu-pipeline-inflight"),
                   "在飞凭据退役必须被受理"))
            return false;

        Check(fx.pass->ResolvePipeline(fx.ph) == nullptr, "受理即身份失效：句柄必须解析不到");
        Check(!fx.pass->IsPipelineCurrent(fx.ph, fx.pipeline), "受理后 IsPipelineCurrent 必须判否");
        Check(fx.pass->GetPipelineLiveCount() == 0, "受理后通道管线存活数必须归零");
        Check(fx.pass->PendingPipelineRetirementCount() == 1, "受理后必须恰好一条在飞退役记录");
        Check(p.device->GetTrackedObjectCount() == window.objs_open,
              "受理不等于销毁：物理 VkPipeline 必须仍被设备跟踪");

        const auto stats = fx.pass->GetPipelineRetirementStats();
        Check(stats.pending_count == 1, "退役队列统计的待释放数必须为 1");
        Check(stats.total_enqueued == 1, "退役队列统计的历史入队数必须为 1");
        Check(stats.total_released == 0, "未证明完成前不得有任何释放");
        return true;
    }

    // ── R1：fail-closed 负例 + 通道级泵 ────────────────────────────────────────
    void RunChannelPumpRound(Probe &p, GraphicsContext &gc)
    {
        PipelineFixture fx;
        if (!fx.Build(gc, *p.device))
            return;

        RenderPassManager    *rpm = gc.GetRenderPassManager();
        ShaderProgramManager *spm = gc.GetMaterialManager();

        // 负例 1：无效句柄必须被拒（无凭据可证明，永远不能销毁）。
        const PipelineHandle invalid;
        Check(!invalid.IsValid(), "默认构造的管线句柄必须无效");
        Check(!fx.pass->RetirePipeline(invalid, GpuSubmissionToken{}, "gpu-pipeline-invalid"),
              "无效句柄的凭据退役必须被拒");

        // 负例 2：有活动 CPU 借用时必须被拒——借用的延迟收割归 ReleasePipeline 独占。
        {
            auto borrow = fx.pass->BorrowPipeline(fx.ph);
            Check(borrow.IsValid(), "存活管线必须可借用");
            Check(!fx.pass->RetirePipeline(fx.ph, GpuSubmissionToken{}, "gpu-pipeline-borrowed"),
                  "有活动借用时凭据退役必须被拒");
            Check(fx.pass->PendingPipelineRetirementCount() == 0, "被拒的退役不得留下记录");
            borrow.Reset();
        }
        Check(fx.pass->ResolvePipeline(fx.ph) == fx.pipeline, "被拒之后身份必须仍然存活");

        // 负例 3：跨通道身份隔离——它通道拿同一句柄必须拒绝。
        RenderPass *other = rpm->AcquireDepthOnlyRenderPass(VK_FORMAT_D32_SFLOAT);
        if (Check(other != nullptr, "对照用深度通道必须可建"))
        {
            Check(!other->HandleOfPipeline(fx.pipeline).IsValid(),
                  "跨通道 HandleOfPipeline 必须隔离（它通道管线无身份）");
            Check(!other->RetirePipeline(fx.ph, GpuSubmissionToken{}, "gpu-pipeline-foreign"),
                  "它通道不得受理本通道管线的退役");

            hgl::ecs::MaterialRuntimePipelineTable table;
            const hgl::ecs::EntityID entity(7u, 1u);
            const ::hgl::mtl::MaterialPipelineConfig config{};
            table.Set(entity, fx.pass, rpm, fx.pipeline, config);
            table.SetDepthPrepass(entity, fx.pass, rpm, hgl::ecs::MaterialDepthPrepassRole::None,
                                  nullptr, {}, nullptr, nullptr, config);
            Check(!table.BorrowDepthPrepassPipeline(entity, fx.pass, rpm),
                  "空深度管线不得借用主管线");
            auto forward = table.Borrow(entity, fx.pass, rpm);
            Check(forward && forward.Get() == fx.pipeline, "主管线必须可按身份借用");
            Check(!fx.pass->IsPipelineCurrent(PipelineHandle{}, fx.pipeline),
                  "非空管线无身份必须判为失效");

            Pipeline *depth = other->CreatePipeline(fx.program, config);
            const RenderPassHandle other_handle = rpm->HandleOf(other);
            const PipelineHandle depth_handle = other->HandleOfPipeline(depth);
            if (Check(depth && other_handle.IsValid() && depth_handle.IsValid(),
                      "深度通道必须建立带身份的独立管线"))
            {
                table.SetDepthPrepass(entity, fx.pass, rpm, hgl::ecs::MaterialDepthPrepassRole::OpaqueDepthOnly,
                                      other, other_handle, depth, fx.program, config);
                auto depth_borrow = table.BorrowDepthPrepassPipeline(entity, fx.pass, rpm);
                Check(depth_borrow && depth_borrow.Get() == depth,
                      "深度管线必须从深度通道借用，而不是主通道");
                table.SetDepthPrepass(entity, fx.pass, rpm, hgl::ecs::MaterialDepthPrepassRole::OpaqueDepthOnly,
                                      fx.pass, other_handle, depth, fx.program, config);
                Check(!table.BorrowDepthPrepassPipeline(entity, fx.pass, rpm),
                      "深度通道指针与身份不匹配时不得登记管线");
                table.SetDepthPrepass(entity, fx.pass, rpm, hgl::ecs::MaterialDepthPrepassRole::OpaqueDepthOnly,
                                      other, other_handle, depth, fx.program, config);
                hgl::ecs::ShaderProgramPipelineKey key(
                    fx.pass, fx.program, fx.pipeline, config, depth, fx.program,
                    hgl::ecs::MaterialDepthPrepassRole::OpaqueDepthOnly, depth_handle, other_handle);
                Check(key.IsCurrent(*fx.pass, rpm), "批键必须按深度管线所属通道验证");
                CheckBatchReplay(table, entity, rpm, fx.pass, fx.program, key);
                Check(other->ReleasePipeline(depth_handle), "有借用的深度管线释放必须被受理");
                Check(!table.BorrowDepthPrepassPipeline(entity, fx.pass, rpm),
                      "退休后的深度身份不得再次借用");
                Check(depth_borrow.Get() == depth, "活动租约期间深度管线必须保活");
                Check(!key.IsCurrent(*fx.pass, rpm), "深度管线失效后批键必须失效");
                depth_borrow = {};
                other->DrainDeferredPipelines();
            }
            forward = {};
            Pipeline *second_depth = other->CreatePipeline(fx.program, config);
            const PipelineHandle second_handle = other->HandleOfPipeline(second_depth);
            if (Check(second_depth && second_handle.IsValid(),
                      "已释放管线后深度通道必须能够重新建立管线"))
            {
                table.SetDepthPrepass(entity, fx.pass, rpm, hgl::ecs::MaterialDepthPrepassRole::OpaqueDepthOnly,
                                      other, other_handle, second_depth, fx.program, config);
                auto depth_borrow = table.BorrowDepthPrepassPipeline(entity, fx.pass, rpm);
                Check(bool(depth_borrow), "新深度管线必须可借用");
                Check(rpm->ReleaseRenderPass(other_handle), "有活动租约的深度通道关闭必须受理");
                Check(!table.BorrowDepthPrepassPipeline(entity, fx.pass, rpm),
                      "深度通道身份关闭后不得再次借用");
                Check(depth_borrow.Get() == second_depth,
                      "已有租约必须同时保活深度通道和管线");
                depth_borrow = {};
            }
            else
                rpm->ReleaseRenderPass(other_handle);
            rpm->DrainDeferredDestroy();
            Check(!table.BorrowDepthPrepassPipeline(entity, fx.pass, rpm),
                  "深度通道销毁后缓存不得访问其载荷");
        }

        // ── C03 用途证据门（c03-shader-pipeline-evidence-gate）──────────────────
        // 图形管线的已登记用途来自绘制绑定（见 PipelineUseGate）。有在飞用途时必须
        // 拒绝退休，且拒绝不得改变任何状态；用途收口（丢弃）后才放行。
        TestPipelineUseEvidenceGate(p, rpm, fx.program);

        InflightWindow window;
        if (!AcceptInflight(p, fx, window))
        {
            window.Close(p, false);
            fx.Cleanup(rpm, spm);
            return;
        }

        // 无预言机 ⇒ 一律保留（fail-closed），记录与物理对象都还在。
        Check(fx.pass->PumpPipelineRetirement(nullptr) == 0, "无预言机时泵不得释放任何记录");
        Check(fx.pass->PendingPipelineRetirementCount() == 1, "无预言机泵动后记录必须仍在");
        Check(p.device->GetTrackedObjectCount() == window.objs_open,
              "无预言机泵动后物理 VkPipeline 必须仍在");

        const bool proven = WaitProven(*p.obs_queue, window.token);
        Check(proven, "在飞提交必须最终拿到完成证明");
        window.Close(p, proven);
        if (!proven)
        {
            fx.Cleanup(rpm, spm);
            return;
        }

        DeviceQueueCompletionOracle oracle(p.obs_queue);
        Check(fx.pass->PumpPipelineRetirement(&oracle) == 1, "证明完成后通道级泵必须恰好释放一条");
        Check(fx.pass->PendingPipelineRetirementCount() == 0, "释放后在飞退役记录必须归零");
        Check(fx.pass->GetPipelineRetirementStats().total_released == 1, "历史释放数必须为 1");
        Check(p.device->GetTrackedObjectCount() == fx.objs_before,
              "释放必须真的销毁物理 VkPipeline（跟踪对象数回到建管线之前）");

        // 再泵一次不得重复销毁（幂等）。
        Check(fx.pass->PumpPipelineRetirement(&oracle) == 0, "空队列再泵必须返回 0");
        Check(p.device->GetTrackedObjectCount() == fx.objs_before, "重复泵动不得改变物理对象数");

        TestDepthPrepassProgramBorrowOwnership(fx, rpm, spm);
    }

    // ── R2：管理器级泵 + 设备级 oracle（任意提交队列）─────────────────────────
    void RunManagerPumpRound(Probe &p, GraphicsContext &gc)
    {
        PipelineFixture fx;
        if (!fx.Build(gc, *p.device))
            return;

        RenderPassManager    *rpm = gc.GetRenderPassManager();
        ShaderProgramManager *spm = gc.GetMaterialManager();

        InflightWindow window;
        if (!AcceptInflight(p, fx, window))
        {
            window.Close(p, false);
            fx.Cleanup(rpm, spm);
            return;
        }

        Check(rpm->PendingPipelineRetirementCount() == 1, "管理器必须看得到通道里的在飞退役记录");
        Check(rpm->PumpPipelineRetirements(nullptr) == 0, "管理器级泵无预言机时不得释放");
        Check(rpm->PendingPipelineRetirementCount() == 1, "管理器级 fail-closed 泵动后记录必须仍在");

        const bool proven = WaitProven(*p.obs_queue, window.token);
        Check(proven, "管理器轮在飞提交必须最终拿到完成证明");
        window.Close(p, proven);
        if (!proven)
        {
            fx.Cleanup(rpm, spm);
            return;
        }

        // 设备级 oracle：凭据来自探针自建队列，不在任何上传队列 wrapper 的登记表里，
        // 只有按环身份现场绑定的设备级来源才判得出来（rh11-gpu-geometry 的修法 A）。
        TrackerCompletionOracle oracle(p.device->GetSubmissionTracker());
        Check(oracle.Query(window.token) == SubmissionCompletion::Complete,
              "设备级 oracle 必须能证明自建队列的凭据");
        Check(rpm->PumpPipelineRetirements(&oracle) == 1, "管理器级泵必须恰好释放一条");
        Check(rpm->PendingPipelineRetirementCount() == 0, "管理器级释放后在飞记录必须归零");
        Check(p.device->GetTrackedObjectCount() == fx.objs_before,
              "管理器级释放必须真的销毁物理 VkPipeline");

        fx.Cleanup(rpm, spm);
    }

    // ── R3：生产帧泵 ──────────────────────────────────────────────────────────
    void RunFramePumpRound(Probe &p, GraphicsContext &gc)
    {
        PipelineFixture fx;
        if (!fx.Build(gc, *p.device))
            return;

        RenderPassManager    *rpm = gc.GetRenderPassManager();
        ShaderProgramManager *spm = gc.GetMaterialManager();

        InflightWindow window;
        if (!AcceptInflight(p, fx, window))
        {
            window.Close(p, false);
            fx.Cleanup(rpm, spm);
            return;
        }

        const bool proven = WaitProven(*p.obs_queue, window.token);
        Check(proven, "帧泵轮在飞提交必须最终拿到完成证明");
        window.Close(p, proven);
        if (!proven)
        {
            fx.Cleanup(rpm, spm);
            return;
        }

        // 生产帧边界驱动的就是这条入口（WorldRenderRunner 每帧调用）。
        Check(gc.PumpAssetRetirement() >= 1, "生产资产帧泵必须释放已证明完成的管线退役");
        Check(rpm->PendingPipelineRetirementCount() == 0, "帧泵后在飞退役记录必须归零");
        Check(p.device->GetTrackedObjectCount() == fx.objs_before,
              "帧泵释放必须真的销毁物理 VkPipeline");

        fx.Cleanup(rpm, spm);
    }

    // ── R4：关闭期收敛（已证明完成但未及泵动）─────────────────────────────────
    // 通道不手工归还：生产关闭顺序是「资产侧收敛泵 → 模块销毁」，
    // 本探针要证的正是这条顺序能把在飞退役兑现，而不是靠调用方自己先泵干净。
    bool RunCloseConvergenceRound(Probe &p, GraphicsContext &gc)
    {
        PipelineFixture fx;
        if (!fx.Build(gc, *p.device))
            return false;

        InflightWindow window;
        if (!AcceptInflight(p, fx, window))
        {
            window.Close(p, false);
            fx.Cleanup(gc.GetRenderPassManager(), gc.GetMaterialManager());
            return false;
        }

        const bool proven = WaitProven(*p.obs_queue, window.token);
        Check(proven, "关闭轮在飞提交必须最终拿到完成证明");
        window.Close(p, proven);
        if (!proven)
        {
            fx.Cleanup(gc.GetRenderPassManager(), gc.GetMaterialManager());
            return false;
        }

        Check(gc.GetRenderPassManager()->PendingPipelineRetirementCount() == 1,
              "关闭前必须仍有一条未泵动的在飞退役记录");
        const size_t objs_before_close = p.device->GetTrackedObjectCount();

        // 材质程序与管线退役无关，照常归还；只有通道刻意不归还，交给上下文关闭路径。
        gc.GetMaterialManager()->Release(fx.program);
        fx.program = nullptr;
        if (fx.backend_up) { ::hgl::mtl::UninstallDomainShaderBuildBackend(); fx.backend_up = false; }
        if (fx.compiler_up) { CloseShaderCompiler(); fx.compiler_up = false; }
        fx.pass = nullptr;

        if (p.device)
        {
            DeviceCloseReport step;
            Check(p.device->PrepareCloseGate(DeviceClosePolicy::Default()).status != DeviceCloseStatus::Error, "设备预检门不得以 Error 结束");
            Check(p.device->CloseStopAdmissions(step), "关闭必须关闭提交准入");
            Check(p.device->CloseResolveRecorded(step), "关闭必须解析已录制命令单元");
            Check(p.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step), "关闭必须排空已提交工作");
            Check(p.device->CloseQuiesce(step), "关闭必须证明静默");
        }

        for (int attempt = 0; attempt < 3 && !gc.IsClosed(); ++attempt)
            gc.Close();

        if (!Check(gc.IsClosed(), "存在已证明的在飞管线退役时上下文关闭必须到达终态"))
            return false;

        Check(p.device->GetTrackedObjectCount() < objs_before_close,
              "关闭期资产收敛泵必须在模块销毁前兑现在飞管线退役");
        return true;
    }

#endif // ULRE_ENABLE_SHADER_PROGRAM_BUILD

    void RunPipelineRetireGPU(Probe &p)
    {
#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
        hgl::AutoDelete<GraphicsContext> graphics{ new GraphicsContext(p.device) };

        auto close_terminal = [&p, &graphics]() -> bool {
            if (p.device)
            {
                DeviceCloseReport step;
                Check(p.device->PrepareCloseGate(DeviceClosePolicy::Default()).status != DeviceCloseStatus::Error, "设备预检门不得以 Error 结束");
                Check(p.device->CloseStopAdmissions(step), "关闭必须关闭提交准入");
                Check(p.device->CloseResolveRecorded(step), "关闭必须解析已录制命令单元");
                Check(p.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step), "关闭必须排空已提交工作");
                Check(p.device->CloseQuiesce(step), "关闭必须证明静默");
            }

            for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
                graphics->Close();
            if (graphics->IsClosed())
                return true;
            const DeviceCloseReport &report = graphics->GetCloseReport();
            GLogError(u8"上下文关闭未到终态：status=%d stage=%d，丢弃所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        if (!Check(graphics->Initialize(), "GraphicsContext 初始化必须完成（失败即缺陷，不算环境跳过）"))
        {
            close_terminal();
            return;
        }

        RunChannelPumpRound(p, *graphics);
        RunManagerPumpRound(p, *graphics);
        RunFramePumpRound(p, *graphics);

        if (RunCloseConvergenceRound(p, *graphics))
            Check(graphics->IsClosed(), "关闭收敛轮之后上下文必须已关闭");
        else
            Check(close_terminal(), "GraphicsContext 关闭必须到达终态");
#else
        (void)p;
        GLogWarning(u8"发行形态无 GLSL 编译器，建不出真管线，跳过图形管线退役真机验收");
#endif
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestPipelineRetireGPU"));

    Probe p;
    if (!p.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        p.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    RunPipelineRetireGPU(p);
    p.Teardown();

    Check(p.validation_errors == 0u, "0 Validation Error：验证层全程（含关闭路径）不得报任何错误");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestPipelineRetireGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestPipelineRetireGPU: %d/%d 项失败 ===", g_failed, g_checks);
    return 1;
}