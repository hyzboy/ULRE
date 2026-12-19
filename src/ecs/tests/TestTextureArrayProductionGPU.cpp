// TestTextureArrayProductionGPU.cpp
// 普通纹理数组生产上传链的故障注入台架：真实 GraphicsContext、TextureManager、
// 共享 Texture2DArray 与 GpuUploadQueue。后续失败/取消/迟到结算用例在同一夹具上扩展。
#include <hgl/scene/core/GraphicsContext.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/scene/module/TextureManager.h>
#include "LifecycleTestAccess.h"
#include <hgl/common/RenderOptions.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/scene/asset/TextureArraySpec.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/Smart.h>
#include <hgl/vk/CommandBuffer.h>
#include <hgl/vk/Device.h>
#include <hgl/vk/DeviceCreator.h>
#include <hgl/vk/Instance.h>
#include <hgl/vk/VKTexture.h>
#include "TestVKValidationCount.h"

using namespace hgl;
using namespace hgl::graph;
using namespace hgl::vk;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_failed = 0;
    bool g_skipped = false;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestTextureArrayProductionGPU: %s", what);
        }
        return ok;
    }

    struct Completed
    {
        int calls = 0;
        UploadTaskState state = UploadTaskState::Queued;
        UploadTaskState last = UploadTaskState::Queued;
        Texture *target = nullptr;
        uint64 task_id = 0;
        uint32 base_layer = 0;
        bool owns_target = true;
        bool proof_required = false;
        bool proof_valid = false;
    };

    void OnCompleted(GpuUploadTask *task, void *user)
    {
        Completed *c = static_cast<Completed *>(user);
        if (!task || !c)
            return;
        ++c->calls;
        c->state = task->state;
        c->last = task->state;
        c->target = task->target_texture;
        c->task_id = task->task_id;
        c->base_layer = task->target_base_layer;
        c->owns_target = task->owns_target_texture;
        c->proof_required = task->require_submission_proof;
        c->proof_valid = task->submission_token.IsValid();
    }

    struct DeviceProbe
    {
        Window *win = nullptr;
        Instance *inst = nullptr;
        Device *device = nullptr;
        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors = 0;
        size_t residual_objects = 0;
        bool close_terminal = false;

        bool Setup()
        {
            InitNativeWindowSystem();
            win = CreateRenderWindow(OS_TEXT("TextureArrayProductionProbe"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation = true;
            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TextureArrayProductionProbe"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }
            device = CreateRenderDevice(inst, win, nullptr);
            return device != nullptr;
        }

        void Teardown()
        {
            if (device)
            {
                device->WaitIdle();
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                close_terminal = report.IsTerminalSuccess();
                residual_objects = device->GetTrackedObjectCount();
                delete device;
                device = nullptr;
            }
            if (validation)
                validation_errors = validation->TotalErrors();
            if (inst) { delete inst; inst = nullptr; }
            if (win) { delete win; win = nullptr; }
        }
    };

    bool CloseGraphics(DeviceProbe &probe, AutoDelete<GraphicsContext> &graphics)
    {
        if (probe.device)
        {
            DeviceCloseReport step;
            (void)probe.device->PrepareCloseGate(DeviceClosePolicy::Default());
            (void)probe.device->CloseStopAdmissions(step);
            (void)probe.device->CloseResolveRecorded(step);
            (void)probe.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step);
            (void)probe.device->CloseQuiesce(step);
        }

        for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
            graphics->Close();

        if (graphics->IsClosed())
            return true;

        graphics.Discard();
        return false;
    }

    bool ReadWhole(const OSString &path, ValueArray<uint8> &out)
    {
        io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;
        out.Resize(static_cast<int>(fis->GetSize()));
        return fis->Read(out.GetData(), fis->GetSize()) == fis->GetSize();
    }

    void FillLayer(uint8 *dst, const uint32 layer)
    {
        for (uint32 i = 0; i < 64; ++i)
            dst[i] = static_cast<uint8>((layer * 71u + i * 13u + 17u) & 255u);
    }

    void TestSharedTargetProductionUpload()
    {
        DeviceProbe probe;
        if (!probe.Setup())
        {
            probe.Teardown();
            g_skipped = true;
            GLogWarning(u8"TestTextureArrayProductionGPU: 无可用设备，台架未验证");
            return;
        }

        AutoDelete<GraphicsContext> graphics{ new GraphicsContext(probe.device) };
        if (!Check(graphics->Initialize(), "真实 GraphicsContext::Initialize 成功"))
        {
            Check(CloseGraphics(probe, graphics), "初始化失败后的上下文关闭");
            probe.Teardown();
            return;
        }

        TextureManager *tm = graphics->GetTextureManager();
        GpuUploadQueue *queue = tm ? tm->GetUploadQueue() : nullptr;

        if (Check(tm && queue, "生产 TextureManager 与 GpuUploadQueue 可用"))
        {
            Texture2DArray *array = tm->CreateTexture2DArray(AnsiString("production-array-fixture"),
                4, 4, 2, VK_FORMAT_R8G8B8A8_UNORM, 1);
            if (Check(array != nullptr, "受管共享数组创建"))
            {
                uint8 layer0[64];
                uint8 layer1[64];
                FillLayer(layer0, 0);
                FillLayer(layer1, 1);

                Completed a;
                Completed b;
                const uint64 first = tm->UploadTextureMipRange(array, layer0, 64, 0, 1,
                    UploadPriority::Normal, OnCompleted, &a, 4, 4, 64, 0, 1, 0, 0, 0);
                const uint64 second = tm->UploadTextureMipRange(array, layer1, 64, 0, 1,
                    UploadPriority::Normal, OnCompleted, &b, 4, 4, 64, 1, 1, 0, 0, 0);

                if (Check(first != 0 && second != 0 && first != second, "两个层上传进入同一生产队列，ID 唯一"))
                {
                    for (int spin = 0; spin < 200 && (a.calls == 0 || b.calls == 0); ++spin)
                    {
                        probe.device->WaitIdle();
                        tm->UpdateUploadQueue();
                        if (a.calls == 0 || b.calls == 0)
                            SleepSecond(0.001);
                    }

                    Check(a.calls == 1 && b.calls == 1, "每层终态回调恰好一次");
                    Check(a.state == UploadTaskState::Completed && b.state == UploadTaskState::Completed,
                        "两个目标共享的层任务均真实完成");
                    Check(a.target == array && b.target == array, "回调携带同一共享数组身份");
                    Check(a.base_layer == 0 && b.base_layer == 1 && a.task_id != b.task_id,
                        "各任务保留独立层索引与任务身份");
                    Check(tm->CountPendingUploadsForTexture(array) == 0,
                        "完成后该共享目标无未结算上传");
                    Check(!a.owns_target && !b.owns_target,
                        "范围上传任务是共享目标的借用者，不得拥有数组");
                    Check(a.proof_required && b.proof_required && a.proof_valid && b.proof_valid,
                        "范围上传以本次提交凭据证明完成");

                    // Q3：在飞 Discarded/排队 Cancelled 不得销毁被借用的共享数组。
                    Completed c1;
                    Completed c2;
                    const uint64 cut1 = tm->UploadTextureMipRange(array, layer0, 64, 0, 1,
                        UploadPriority::Normal, OnCompleted, &c1, 4, 4, 64, 0, 1, 0, 0, 0);
                    const uint64 cut2 = tm->UploadTextureMipRange(array, layer1, 64, 0, 1,
                        UploadPriority::Normal, OnCompleted, &c2, 4, 4, 64, 1, 1, 0, 0, 0);
                    Check(cut1 != 0 && cut2 != 0, "共享目标双任务入队");
                    queue->Update();
                    Check(queue->CancelUpload(cut1) && queue->CancelUpload(cut2),
                        "撤销在飞与排队的共享目标任务");
                    for (int spin = 0; spin < 200 && (c1.calls == 0 || c2.calls == 0); ++spin)
                    {
                        probe.device->WaitIdle();
                        tm->UpdateUploadQueue();
                        if (c1.calls == 0 || c2.calls == 0)
                            SleepSecond(0.001);
                    }
                    Check(c1.calls == 1 && c2.calls == 1,
                        "两个被撤销任务各通知恰好一次");
                    if (!Check((c1.state == UploadTaskState::Discarded || c1.state == UploadTaskState::Cancelled)
                       && (c2.state == UploadTaskState::Cancelled || c2.state == UploadTaskState::Discarded),
                        "取消终态不冒充 Completed"))
                        GLogError(u8"Q3 cancel states first=%d second=%d", static_cast<int>(c1.state), static_cast<int>(c2.state));
                    Check(tm->CountPendingUploadsForTexture(array) == 0,
                        "撤销任务结清后共享目标仍有唯一管理侧所有权");

                    Completed after_cut;
                    const uint64 again = tm->UploadTextureMipRange(array, layer0, 64, 0, 1,
                        UploadPriority::Normal, OnCompleted, &after_cut, 4, 4, 64, 0, 1, 0, 0, 0);
                    for (int spin = 0; spin < 200 && again != 0 && after_cut.calls == 0; ++spin)
                    {
                        probe.device->WaitIdle();
                        tm->UpdateUploadQueue();
                        if (after_cut.calls == 0)
                            SleepSecond(0.001);
                    }
                    Check(again != 0 && after_cut.calls == 1 && after_cut.state == UploadTaskState::Completed,
                        "共享数组在任务撤销后仍可继续上传（未被单任务提前销毁）");

                    // 普通数组层的生产提交必须自带逐任务凭据且不拥有共享目标。
                    uint8 layer2[64];
                    FillLayer(layer2, 0);
                    TextureCreateInfo *layer_tci = new TextureCreateInfo(VK_FORMAT_R8G8B8A8_UNORM,
                        U8String(U8_TEXT("array-production-layer")));
                    layer_tci->extent = {4, 4, 1};
                    layer_tci->origin_mipmaps = 1;
                    layer_tci->target_mipmaps = 1;
                    layer_tci->pixels = layer2;
                    layer_tci->total_bytes = 64;
                    Completed queued;
                    const uint64 layer_task = tm->CreateTexture2DArrayLayerAsync(array, 0, layer_tci,
                        UploadPriority::Normal, OnCompleted, &queued);
                    GpuUploadTask *raw = layer_task ? queue->FindTask(layer_task) : nullptr;
                    Check(raw != nullptr && raw->require_submission_proof && !raw->owns_target_texture,
                        "普通数组层任务要求提交凭据且借用共享数组");
                    if (layer_task != 0)
                    {
                        Check(queue->CancelUpload(layer_task), "普通数组层的排队测试任务可撤销");
                        tm->UpdateUploadQueue();
                        Check(queued.calls == 1 && queued.state == UploadTaskState::Cancelled,
                            "普通数组层撤销不破坏共享数组");
                    }
                    Check(tm->CountPendingUploadsForTexture(array) == 0,
                        "普通数组层取消后无在途任务");

                    // A1：从规约与层字节驱动新的管理侧生产操作，逐层经真实 GPU 上传并整组发布。
                    {
                        const TextureURI array_uri = TextureURI::Parse(
                            OS_TEXT("texarray:file:ShaderLibrary/asset/texarray/mip_levels_rgba8.texarray.toml"));
                        const TextureHandle array_handle = tm->GetOrCreateTextureArrayAsset(array_uri);
                        const OSString spec_path = scene::ResolveTextureArraySpecPath(array_uri);
                        ValueArray<uint8> spec_bytes;
                        ValueArray<uint8> layer_bytes;
                        const bool files_ok = ReadWhole(spec_path, spec_bytes)
                            && ReadWhole(OS_TEXT("res/image/mipmaps/MipLevels.RGBA8.Tex2D"), layer_bytes);
                        Check(array_handle.IsValid() && files_ok, "数组规约与层字节读取");
                        if (array_handle.IsValid() && files_ok)
                        {
                            const uint64 op_id = tm->StartTextureArrayOperation(array_handle, spec_path);
                            Check(op_id != 0, "管理侧创建普通数组操作");
                            Check(tm->BindTextureArraySpecRequest(op_id, 7001), "绑定规约 IO 请求");
                            TextureAsset *array_asset = tm->ResolveTextureAsset(array_handle);
                            Check(tm->OnTextureArraySpecLoaded(op_id, 7001, spec_bytes.GetData(), spec_bytes.GetCount())
                                && array_asset && array_asset->GetTexture() != nullptr && !array_asset->IsReady(),
                                "规约加载分配未发布共享数组并绑定待发布本体");

                            uint32 layer = 999;
                            OSString layer_uri;
                            Check(tm->AcquireTextureArrayLayer(op_id, 2, layer, layer_uri) && layer == 0,
                                "共同操作取得下一层读取名额");
                            tm->BindTextureArrayLayerRequest(op_id, layer, 7002);
                            Check(tm->OnTextureArrayLayerLoaded(op_id, layer, 7002,
                                    layer_bytes.GetData(), layer_bytes.GetCount()),
                                "层字节提交到真实 GPU 上传队列");
                            for (int spin = 0; spin < 300 && !array_asset->IsReady(); ++spin)
                            {
                                probe.device->WaitIdle();
                                tm->UpdateUploadQueue();
                                if (!array_asset->IsReady())
                                    SleepSecond(0.001);
                            }
                            Check(array_asset->IsReady() && array_asset->GetTexture() != nullptr,
                                "全部层完成后整组发布 Resident");
                            Check(array_asset->IsTextureArrayLayerReady(0)
                                && tm->CountTextureArrayOperations() == 0,
                                "完成层快照与操作回收一致");
                            Texture2DArray *published = static_cast<Texture2DArray *>(array_asset->GetTexture());
                            TextureManagerTestAccess::Destroy(*tm, published);
                            array_asset->AbandonPendingArrayTexture();
                            tm->UpdateUploadQueue();
                        }
                    }

                    // Q1：队列已关闭时 Enqueue 拒绝并消费任务（恰好一次终态）。
                    // 生产 UploadTextureMipRange 不得在返回 0 后再次删除队列已释放的任务。
                    Check(queue->Close() == GpuUploadQueue::CloseResult::Closed,
                        "空队列关闭成功，准备拒绝路径");
                    Completed rejected;
                    const uint64 refused = tm->UploadTextureMipRange(array, layer0, 64, 0, 1,
                        UploadPriority::Normal, OnCompleted, &rejected, 4, 4, 64, 0, 1, 0, 0, 0);
                    Check(refused == 0, "关闭后的生产范围上传明确返回 0");
                    Check(rejected.calls == 1 && rejected.state == UploadTaskState::Cancelled,
                        "排队前拒绝恰好派发一次 Cancelled 回调");
                }

                TextureManagerTestAccess::Destroy(*tm, array);
                probe.device->WaitIdle();
                tm->UpdateUploadQueue();
            }
        }

        Check(CloseGraphics(probe, graphics), "GraphicsContext 关闭到终态");
        graphics = nullptr;
        probe.Teardown();
        Check(probe.close_terminal, "设备关闭到终态");
        Check(probe.residual_objects == 0, "台架结束无设备对象泄漏");
        Check(probe.validation_errors == 0, "台架无 Vulkan 验证错误");
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestTextureArrayProductionGPU"));
    TestSharedTargetProductionUpload();
    if (g_failed != 0)
    {
        GLogError(u8"TestTextureArrayProductionGPU: failed=%d checks=%d", g_failed, g_checks);
        return 1;
    }
    if (g_skipped)
    {
        GLogWarning(u8"TestTextureArrayProductionGPU: 无设备，未取得证据");
        return 77;
    }
    GLogInfo(u8"TestTextureArrayProductionGPU: 全部通过 checks=%d", g_checks);
    return 0;
}
