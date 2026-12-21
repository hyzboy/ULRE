// TestTextureArrayProductionGPU.cpp
// 普通纹理数组生产上传链的故障注入台架：真实 GraphicsContext、TextureManager、
// 共享 Texture2DArray 与 GpuUploadQueue。后续失败/取消/迟到结算用例在同一夹具上扩展。
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/scene/module/TextureManager.h>
#include "LifecycleTestAccess.h"
#include <hgl/common/RenderOptions.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/scene/assets/TextureArraySpec.h>
#include <hgl/scene/texture/TextureLoader.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/Smart.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/VKTexture.h>
#include "TestVKValidationCount.h"

using namespace hgl;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::ecs;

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

    void MakeTinyTexture(ValueArray<uint8> &out, const uint8 seed)
    {
        TextureFileHeader header{};
        memcpy(header.id_str, "Texture\x1a", 7);
        header.version = 0;
        header.width = 4;
        header.height = 4;
        header.depth = 1;
        header.mipmaps = 1;
        header.pixel_format.channels = 4;
        header.pixel_format.colors[0] = 'R';
        header.pixel_format.colors[1] = 'G';
        header.pixel_format.colors[2] = 'B';
        header.pixel_format.colors[3] = 'A';
        header.pixel_format.bits[0] = header.pixel_format.bits[1] = 8;
        header.pixel_format.bits[2] = header.pixel_format.bits[3] = 8;
        header.pixel_format.datatype = 3; // VulkanBaseType::UNORM
        out.Resize(static_cast<int>(TextureFileHeaderLength) + 64);
        memcpy(out.GetData(), &header, TextureFileHeaderLength);
        uint8 *pixels = out.GetData() + TextureFileHeaderLength;
        for (int i = 0; i < 64; ++i)
            pixels[i] = static_cast<uint8>((seed + i * 11u) & 255u);
    }

    AnsiString MakeTwoLayerSpec(const char *name)
    {
        AnsiString text = "schema = 2\nname = \"";
        text += name;
        text += "\"\nwidth = 4\nheight = 4\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\n"
                "[[layers]]\nuri = \"file:a.Tex2D\"\n"
                "[[layers]]\nuri = \"file:b.Tex2D\"\n";
        return text;
    }

    uint64 BeginSyntheticArray(TextureManager *tm, const OSString &spec_uri,
                               const OSString &spec_path, const AnsiString &spec_text,
                               TextureHandle &out_handle, uint64 request_id)
    {
        out_handle = tm->GetOrCreateTextureArrayAsset(TextureURI::Parse(spec_uri));
        if (!out_handle.IsValid())
            return 0;
        const uint64 op = tm->StartTextureArrayOperation(out_handle, spec_path);
        if (!op || !tm->BindTextureArraySpecRequest(op, request_id))
            return 0;
        if (!tm->OnTextureArraySpecLoaded(op, request_id, spec_text.c_str(), spec_text.Length()))
            return 0;
        return op;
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
                            OS_TEXT("texarray:file:res/image/texarray/mip_levels_rgba8.texarray.toml"));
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
                            Check(tm->StartTextureArrayOperation(array_handle, spec_path) == op_id,
                                "同一资产的活跃数组操作合并为同一操作编号");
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

                    // A2-1：A 层已就绪，B 层读盘失败；保留 A 层，冻结状态，拒绝迟到 IO。
                    {
                        ValueArray<uint8> tex_a;
                        ValueArray<uint8> tex_b;
                        MakeTinyTexture(tex_a, 0x21);
                        MakeTinyTexture(tex_b, 0x63);
                        const AnsiString spec = MakeTwoLayerSpec("a2_partial");
                        const OSString uri_text = OS_TEXT("texarray:file:unit_test/a2_partial.texarray.toml");
                        TextureHandle h;
                        const uint64 op = BeginSyntheticArray(tm, uri_text,
                            scene::ResolveTextureArraySpecPath(TextureURI::Parse(uri_text)),
                            spec, h, 4101);
                        Check(op != 0, "A2 部分失败用例操作建立");
                        if (op != 0)
                        {
                            uint32 la = 99, lb = 99;
                            OSString ua, ub;
                            Check(tm->AcquireTextureArrayLayer(op, 2, la, ua)
                                && tm->AcquireTextureArrayLayer(op, 2, lb, ub) && la == 0 && lb == 1,
                                "A2 两路层读取准入");
                            tm->BindTextureArrayLayerRequest(op, la, 4111);
                            tm->BindTextureArrayLayerRequest(op, lb, 4112);
                            Check(tm->OnTextureArrayLayerLoaded(op, la, 4111, tex_a.GetData(), tex_a.GetCount()),
                                "A2 第一层进入 GPU 上传");
                            TextureAsset *asset = tm->ResolveTextureAsset(h);
                            for (int spin = 0; spin < 250 && asset
                                 && asset->GetTextureArrayLayerState(0) != TextureArrayLayerState::Ready; ++spin)
                            {
                                probe.device->WaitIdle();
                                tm->UpdateUploadQueue();
                                if (asset && asset->GetTextureArrayLayerState(0) != TextureArrayLayerState::Ready)
                                    SleepSecond(0.001);
                            }
                            Check(asset && asset->GetTextureArrayLayerState(0) == TextureArrayLayerState::Ready,
                                "A2 第一层真实上传并可见");

                            tm->OnTextureArrayRequestFailed(op, 4112, lb, false);
                            Check(asset && asset->GetPayloadState() == PayloadState::LoadFailed
                                && asset->GetTexture() != nullptr && !asset->IsReady(),
                                "A2 失败后保留已就绪层本体但整组不发布");
                            Check(asset && asset->GetTextureArrayLayerState(0) == TextureArrayLayerState::Ready
                                && asset->GetTextureArrayLayerState(1) == TextureArrayLayerState::Failed,
                                "A2 层快照冻结：Ready 保留、失败层明确");
                            if (asset)
                            {
                                MaterialTextureAuthoringResource res;
                                res.texture = h;
                                res.kind = MaterialTextureResourceKind::Texture2DArray;
                                res.required = true;
                                res.array_layer = 0;
                                res.per_layer_ready = true;
                                Check(res.IsReady(tm) && !res.IsTerminallyFailed(tm),
                                    "A2 显式逐层消费者继续看到已就绪层");
                                res.array_layer = 1;
                                Check(!res.IsReady(tm) && res.IsTerminallyFailed(tm),
                                    "A2 显式失败层报终态失败");
                                res.per_layer_ready = false;
                                res.array_layer = 0;
                                Check(!res.IsReady(tm),
                                    "A2 普通整组消费者不把部分数组当就绪");
                            }
                            const Texture *frozen = asset ? asset->GetTexture() : nullptr;
                            Check(!tm->OnTextureArrayLayerLoaded(op, lb, 4112, tex_b.GetData(), tex_b.GetCount()),
                                "A2 失败后迟到 IO 完成被拒，不提交新上传");
                            tm->OnTextureArrayRequestFailed(op, 4112, lb, false);
                            Check(tm->CountTextureArrayOperations() == 0 && asset
                                && asset->GetTexture() == frozen
                                && asset->GetTextureArrayLayerState(1) == TextureArrayLayerState::Failed,
                                "A2 重复失败不扩展 Ready、不重复退休");
                        }
                    }

                    // A2-2：GPU 拒绝且另一层 IO 在途；资产无就绪层，最后迟到 IO 后退休一次。
                    {
                        ValueArray<uint8> tex_a;
                        ValueArray<uint8> tex_b;
                        MakeTinyTexture(tex_a, 0x17);
                        MakeTinyTexture(tex_b, 0x44);
                        const AnsiString spec = MakeTwoLayerSpec("a2_gpu_fail");
                        const OSString uri_text = OS_TEXT("texarray:file:unit_test/a2_gpu_fail.texarray.toml");
                        TextureHandle h;
                        const uint64 op = BeginSyntheticArray(tm, uri_text,
                            scene::ResolveTextureArraySpecPath(TextureURI::Parse(uri_text)),
                            spec, h, 4201);
                        Check(op != 0, "A2 GPU 失败用例操作建立");
                        if (op != 0)
                        {
                            uint32 la = 99, lb = 99;
                            OSString ua, ub;
                            tm->AcquireTextureArrayLayer(op, 2, la, ua);
                            tm->AcquireTextureArrayLayer(op, 2, lb, ub);
                            tm->BindTextureArrayLayerRequest(op, la, 4211);
                            tm->BindTextureArrayLayerRequest(op, lb, 4212);
                            tm->OnTextureArrayLayerLoaded(op, la, 4211, tex_a.GetData(), tex_a.GetCount());
                            const uint64 first_task = tm->GetTextureArrayLayerTask(op, la);
                            Check(first_task != 0 && queue->CancelUpload(first_task),
                                "A2 撤销排队中的层上传任务");
                            probe.device->WaitIdle();
                            tm->UpdateUploadQueue();
                            TextureAsset *asset = tm->ResolveTextureAsset(h);
                            Check(asset && asset->GetPayloadState() == PayloadState::LoadFailed
                                && asset->GetTexture() == nullptr,
                                "A2 GPU 任务未完成且无 Ready 层时清空可见本体");
                            Check(tm->CountTextureArrayOperations() == 1,
                                "A2 GPU 失败后仍保留操作等待另一层 IO 结算");
                            Check(!tm->OnTextureArrayLayerLoaded(op, lb, 4212, tex_b.GetData(), tex_b.GetCount()),
                                "A2 已失败操作拒绝迟到层 IO");
                            Check(tm->CountTextureArrayOperations() == 0,
                                "A2 最后依赖结清后操作与未发布数组退休");
                            Check(tm->CountPendingUploadsForTexture(nullptr) == 0,
                                "A2 队列无额外上传");
                        }
                    }

                    // A2-3：IO 拒绝可重试；未知提交不能按水位完成，关闭须先终结绑定操作。
                    {
                        ValueArray<uint8> tex_a;
                        MakeTinyTexture(tex_a, 0x55);
                        const AnsiString spec = MakeTwoLayerSpec("a2_unknown");
                        const OSString uri_text = OS_TEXT("texarray:file:unit_test/a2_unknown.texarray.toml");
                        TextureHandle h;
                        const uint64 op = BeginSyntheticArray(tm, uri_text,
                            scene::ResolveTextureArraySpecPath(TextureURI::Parse(uri_text)),
                            spec, h, 4301);
                        Check(op != 0, "A2 取消/未知用工操作建立");
                        if (op != 0)
                        {
                            uint32 layer = 99;
                            OSString uri;
                            Check(tm->AcquireTextureArrayLayer(op, 2, layer, uri) && layer == 0,
                                "A2 取得首层名额");
                            tm->OnTextureArrayLayerRequestRefused(op, layer);
                            Check(tm->ResolveTextureAsset(h)
                                    ->GetTextureArrayLayerState(0) == TextureArrayLayerState::Queued,
                                "A2 IO 提交被拒退回 Queued");
                            Check(tm->AcquireTextureArrayLayer(op, 2, layer, uri) && layer == 0,
                                "A2 拒绝后可重试同一层");
                            tm->BindTextureArrayLayerRequest(op, layer, 4311);
                            tm->OnTextureArrayLayerLoaded(op, layer, 4311, tex_a.GetData(), tex_a.GetCount());
                            SubmissionFaults::Arm(kSubmissionFaultSubmitUnknown, 1);
                            probe.device->WaitIdle();
                            tm->UpdateUploadQueue();
                            SubmissionFaults::Clear();
                            TextureAsset *asset = tm->ResolveTextureAsset(h);
                            Check(asset && !asset->IsReady() && tm->CountTextureArrayOperations() == 1
                                && tm->CountPendingUploadsForTexture(asset ? asset->GetTexture() : nullptr) == 1,
                                "A2 未知提交保活且未提前发布");
                            tm->StopTextureArrayOperations();
                            Check(asset && asset->GetPayloadState() == PayloadState::LoadFailed
                                && tm->CountTextureArrayOperations() == 1,
                                "A2 关闭停止准入、取消排队但等待在飞证明");
                            probe.device->WaitIdle();
                            Check(queue->Quiesce() == GpuUploadQueue::QuiesceOutcome::Quiesced,
                                "A2 设备静默证明后终结未知提交");
                            Check(tm->CountTextureArrayOperations() == 0,
                                "A2 取得最后完成证明后退休操作");
                        }
                    }

                    // W20：真实 LoadedFileManager 线程 -> TextureStreamingSystem 回调 -> 管理侧数组操作。
                    // 成功规约整组 Resident；坏层规约经真实 IO 失败并结清操作，不使用直接回调桩。
                    {
                        const OSString io_dir = OS_TEXT("ulre_test_array_realio");
                        auto cleanup_io_dir = [&]()
                        {
                            filesystem::FileDelete(OS_TEXT("ulre_test_array_realio/a.Tex2D"));
                            filesystem::FileDelete(OS_TEXT("ulre_test_array_realio/b.Tex2D"));
                            filesystem::FileDelete(OS_TEXT("ulre_test_array_realio/good.texarray.toml"));
                            filesystem::FileDelete(OS_TEXT("ulre_test_array_realio/bad.texarray.toml"));
                            filesystem::DeletePath(io_dir);
                        };
                        if (filesystem::IsDirectory(io_dir))
                            cleanup_io_dir();
                        Check(filesystem::MakePath(io_dir), "真实 IO 用例临时目录建立");
                        ValueArray<uint8> tiny_a;
                        ValueArray<uint8> tiny_b;
                        MakeTinyTexture(tiny_a, 0x2Au);
                        MakeTinyTexture(tiny_b, 0x7Cu);
                        bool io_files_ok = filesystem::SaveMemoryToFile(OS_TEXT("ulre_test_array_realio/a.Tex2D"),
                            tiny_a.GetData(), tiny_a.GetCount()) == tiny_a.GetCount()
                            && filesystem::SaveMemoryToFile(OS_TEXT("ulre_test_array_realio/b.Tex2D"),
                            tiny_b.GetData(), tiny_b.GetCount()) == tiny_b.GetCount();
                        auto save_spec = [&](const OSString &path, const char *layer_b_uri)
                        {
                            AnsiString spec = "schema = 2\nname = \"realio\"\nwidth = 4\nheight = 4\n"
                                "format = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\n"
                                "[[layers]]\nuri = \"file:ulre_test_array_realio/a.Tex2D\"\n"
                                "[[layers]]\nuri = \"";
                            spec += layer_b_uri;
                            spec += "\"\n";
                            return filesystem::SaveMemoryToFile(path, spec.c_str(), spec.Length()) == spec.Length();
                        };
                        io_files_ok = io_files_ok
                            && save_spec(OS_TEXT("ulre_test_array_realio/good.texarray.toml"), "file:ulre_test_array_realio/b.Tex2D")
                            && save_spec(OS_TEXT("ulre_test_array_realio/bad.texarray.toml"), "file:ulre_test_array_realio/missing.Tex2D");
                        Check(io_files_ok, "真实 IO 规约与层临时文件写入");

                        if (io_files_ok)
                        {
                            const TextureHandle good = tm->GetOrCreateTextureArrayAsset(
                                TextureURI::Parse(OS_TEXT("texarray:file:ulre_test_array_realio/good.texarray.toml")));
                            const TextureHandle bad = tm->GetOrCreateTextureArrayAsset(
                                TextureURI::Parse(OS_TEXT("texarray:file:ulre_test_array_realio/bad.texarray.toml")));
                            Check(good.IsValid() && bad.IsValid(), "真实 IO 两数组句柄注册");

                            {
                                ECSContext io_ctx("ArrayRealIOTest");
                                io_ctx.Environment().SetGraphicsContext(graphics);
                                auto io_system = io_ctx.RegisterSystem<ecs::TextureStreamingSystem>();
                                Check(io_system != nullptr, "真实 IO 驱动系统注册");
                                TextureAsset *good_asset = tm->ResolveTextureAsset(good);
                                TextureAsset *bad_asset = tm->ResolveTextureAsset(bad);
                                bool converged = false;
                                if (io_system && good_asset && bad_asset)
                                {
                                    for (int spin = 0; spin < 1200; ++spin)
                                    {
                                        io_system->Update(1.0f / 120.0f);
                                        probe.device->WaitIdle();
                                        tm->UpdateUploadQueue();
                                        if (good_asset->IsReady()
                                            && bad_asset->GetPayloadState() == PayloadState::LoadFailed
                                            && tm->CountTextureArrayOperations() == 0)
                                        {
                                            converged = true;
                                            break;
                                        }
                                        SleepSecond(0.001);
                                    }
                                }
                                Check(converged, "真实异步 IO 数组成功/失败路径均有界收敛");
                                Check(good_asset && good_asset->IsReady()
                                    && good_asset->GetTexture() != nullptr
                                    && good_asset->IsTextureArrayLayerReady(0)
                                    && good_asset->IsTextureArrayLayerReady(1),
                                    "真实 IO 成功数组整组发布且层快照就绪");
                                Check(bad_asset && bad_asset->GetPayloadState() == PayloadState::LoadFailed
                                    && !bad_asset->IsReady(),
                                    "真实 IO 缺层数组终态失败且不发布");
                                Check(tm->CountTextureArrayOperations() == 0,
                                    "真实 IO 成功与失败操作全部结清");
                                if (io_system)
                                    io_system->Shutdown();
                                Check(tm->CountTextureArrayOperations() == 0,
                                    "真实 IO 关闭后无残留数组操作");
                            }
                        }
                        cleanup_io_dir();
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
