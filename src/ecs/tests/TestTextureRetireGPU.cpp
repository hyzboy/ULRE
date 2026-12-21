/**
 * @file TestTextureRetireGPU.cpp
 * @brief rh11-gpu-texture：纹理凭据 scoped 退休的真机验收。
 *
 * 证明什么（全部在真实 Vulkan 设备 + 真实在飞提交上完成）：
 *   1. fail-closed 负例：无效句柄 / 无有效凭据 / 壳体在途（异步请求索引命中）一律拒绝受理，
 *      且拒绝后句柄身份、资产计数、退休队列形态完全不变。
 *   2. 在飞受理：凭据仍 Pending 时受理成功 ⇒ 句柄身份立刻失效、运行期表计数递减、
 *      壳体进入退休队列等待证明；未证明时泵（含 nullptr 泵）绝不归还。
 *   3. 证明后归还：管理器级泵按设备级 tracker 判定完成，恰好归还一个壳体，再泵返回 0。
 *   4. 生产接线：`TextureManager::Destory()` 自动把壳体句柄泊入凭据退休请求簿，
 *      `GraphicsContext::DispatchCredentialRetires()` 受理、`PumpAssetRetirement()` 帧级归还。
 *   5. 物理链与资产链是两条独立链：资产壳体退休**不销毁** VkImage（`TextureAsset::OnUnloadPayload`
 *      只放弃观察权）；物理回收只走 `Destory()` + 退休时钟水位，且空转 `UpdateUploadQueue()`
 *      不推进回收（阈值只认已成功提交计数）。
 *   6. 关闭期收敛：已受理未手工泵的退休条目由上下文关闭期资产收敛泵兑现，关闭到终态且零残留。
 *   7. 材质行可达性（c24d-material-texture-uses）：bindless 材质采样无法在录制期登记成
 *      命令单元用途（用途集合只有 48 槽编译期硬上限），因此「这张图还有没有人在用」的
 *      权威证据是**材质纹理引用行本身**。本轮真机证明：行未写 ⇒ 判未引用；行写入该句柄
 *      ⇒ 判被引用且退休门拒绝受理；行凭据退休并收割 ⇒ 判未引用且退休门放行。
 *
 * 不声称什么：
 *   - 不声称「借用中拒绝退役」：`TextureManager` / `TextureAssetTable` 均无公共 Borrow 入口，
 *     真机无法经生产 API 构造该负例，该判据由离线台架（TestResourceTelemetryLedger 等）覆盖。
 *   - 不声称 bindless 槽回收：本用例不注册 bindless 句柄，槽位判据归 rh5-bindless-slots。
 *     （例外：R4 轮为了构造材质行引用，会注册一个句柄并等它随纹理退休一同兑现；仍不校验
 *     槽号复用策略。）
 *   - 不声称上传内容正确性：逐字节回读归 TestTextureUploadRetireGPU。
 *
 * 运行要求：工作目录必须是仓库根（ctest 已设 WORKING_DIRECTORY）。
 * 无设备时自行跳过；设备就位后任何失败一律判红，不当作环境跳过。
 */

#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/scene/module/MaterialTextureReferencePool.h>
#include <hgl/scene/module/SSBOBufferRegistry.h>
#include <hgl/scene/module/TextureManager.h>
#include "LifecycleTestAccess.h"
#include <hgl/common/RenderOptions.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include <hgl/render/vulkan/TextureRetireClock.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKBindlessTextureManager.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/VKObjectNameBuilder.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/VKTextureCreateInfo.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/DeviceMemoryPool.h>

#include "TestVKValidationCount.h"

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_failed = 0;
    int g_skipped = 0;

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

    void Skip(const char *reason)
    {
        ++g_skipped;
        GLogWarning(u8"[SKIP] %s", reason);
    }

    void FillPattern(uint32_t *out, const int count, const uint32_t seed)
    {
        for (int i = 0; i < count; ++i)
            out[i] = (0x5A7E0000u ^ (uint32_t(i) * 2654435761u)) + seed;
    }

    struct UploadRecord
    {
        int             calls   = 0;
        UploadTaskState state   = UploadTaskState::Queued;
        Texture        *texture = nullptr;
    };

    void OnUpload(GpuUploadTask *task, void *user_data)
    {
        UploadRecord *rec = static_cast<UploadRecord *>(user_data);
        if (!rec || !task)
            return;
        ++rec->calls;
        rec->state   = task->state;
        rec->texture = task->target_texture;
    }

    ColorTextureCreateInfo *MakeRGBA8TCI(const void *pixels, const uint32_t w, const uint32_t h,
                                         const char *name)
    {
        ColorTextureCreateInfo *tci = new ColorTextureCreateInfo(
            PF_RGBA8UN, VkExtent2D{ w, h }, U8String((const u8char *)name));
        tci->pixels         = const_cast<void *>(pixels);
        tci->total_bytes    = VkDeviceSize(w) * h * 4;
        tci->origin_mipmaps = 1;
        tci->target_mipmaps = 1;
        return tci;
    }

    constexpr VkDeviceSize kFillBytes  = VkDeviceSize(128) * 1024 * 1024;
    constexpr uint32       kFillRounds = 8;

    struct Probe
    {
        Window                                 *win        = nullptr;
        Instance                         *inst       = nullptr;
        Device                           *device     = nullptr;
        hgl::render::vulkan::Queue                            *obs_queue  = nullptr;
        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t                                validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestTextureRetireGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestTextureRetireGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            obs_queue = device->CreateQueue(ObjectNameBuilder("TexRetireObsQueue"), 4);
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

    /// 在飞窗口：同一队列上重复填充 128 MiB 设备缓冲，制造毫秒级的 Pending 区间。
    /// 窗口自身（VkBuffer / VkDeviceMemory / 命令缓冲）同样是被跟踪对象，故物理判据的
    /// 基线必须取在窗口建好之后、受理之前。
    struct InflightWindow
    {
        Buffer     *fill = nullptr;
        RenderCmdBuffer  *cmd  = nullptr;
        GpuSubmissionToken token;
        size_t             objs_open = 0;

        bool Open(Probe &p)
        {
            fill = p.device->CreateBuffer(ObjectNameBuilder("TexRetireFill"),
                                          VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                          kFillBytes, kFillBytes, nullptr,
                                          BufferAllocPolicy::GPUDeviceLocal);
            if (!Check(fill != nullptr, "在飞窗口的大块填充缓冲必须创建成功"))
                return false;

            cmd = p.device->CreateRenderCommandBuffer(ObjectNameBuilder("TexRetireInflightCmd"));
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

    /// 两张声明的纹理引用行：行距 16B，容量 4（物理 5 行，行 0 恒为零行）。
    void MakeTextureRowDefinition(::hgl::mtl::ResolvedMaterial &definition,
                                  ::hgl::mtl::MaterialTextureReferenceLayout &layout)
    {
        definition = ::hgl::mtl::ResolvedMaterial{};
        definition.domain_name = "RH11TextureRowReference";

        layout = ::hgl::mtl::MaterialTextureReferenceLayout{};
        layout.layout_hash = 0x51D0CEu;
        layout.reference_count = 2;
        layout.row_stride =
            layout.reference_count * static_cast<uint32_t>(sizeof(::hgl::mtl::MaterialTextureReference));
        layout.max_configuration_count = 4;
    }

    void Run(Probe &probe)
    {
        // GraphicsContext 析构按 fail-fast 契约 abort：关闭未到终态宁可丢弃所有权
        // 也不把契约违约升级成整个套件的崩溃（PL8 / rh6-upload 同口径）。
        hgl::AutoDelete<GraphicsContext> graphics { new GraphicsContext(probe.device) };

        auto close_terminal = [&probe, &graphics]() -> bool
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

            const DeviceCloseReport &report = graphics->GetCloseReport();
            GLogError(u8"rh11-gpu-texture 关闭未到终态：status=%d stage=%d，丢弃上下文所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        if (!graphics->Initialize())
        {
            Check(false, "设备已就位，GraphicsContext::Initialize() 必须完成（失败即缺陷）");
            Check(close_terminal(), "上下文必须关闭到终态（Initialize 失败退出路径）");
            return;
        }

        TextureManager *tm = graphics->GetTextureManager();
        if (!tm || !tm->GetUploadQueue())
        {
            Check(false, "设备已就位，TextureManager 与其生产上传队列必须就绪（失败即缺陷）");
            Check(close_terminal(), "上下文必须关闭到终态（管理器未就绪退出路径）");
            return;
        }

        Device   *device = probe.device;
        GpuUploadQueue *queue  = tm->GetUploadQueue();

        tm->UpdateUploadQueue();

        // 懒创建常驻设施预热：命令池 / fence 环若留给首轮触发，会永久落在轮次基线之外。
        Check(device->GetReadbackQueue() != nullptr, "读回托管队列必须可创建（轮次基线预热）");

        auto pump_until = [&](const UploadRecord &rec, int max_rounds) -> bool
        {
            for (int i = 0; i < max_rounds; ++i)
            {
                device->WaitIdle();
                tm->UpdateUploadQueue();
                if (rec.calls > 0)
                    return true;
            }
            return rec.calls > 0;
        };

        hgl::render::vulkan::Queue *clock_queue = queue->GetGraphicsQueue() ? queue->GetGraphicsQueue()
                                                             : queue->GetTransferQueue();
        if (!Check(clock_queue != nullptr, "退休时钟必须绑定到真实 Queue（失败即缺陷）"))
        {
            Check(close_terminal(), "上下文必须关闭到终态（时钟缺失退出路径）");
            return;
        }
        tm->SetRetireClockQueue(clock_queue);

        auto tick_clock = [&]() -> bool
        {
            RenderCmdBuffer *cmd =
                device->CreateRenderCommandBuffer(ObjectNameBuilder("TexAssetRetireClockCmd"));
            if (!cmd)
                return false;

            bool ok = cmd->Begin() && cmd->End();
            if (ok)
            {
                const SubmitResult res = clock_queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
                ok = res.IsSubmitted();
            }

            if (ok)
                device->WaitIdle();
            delete cmd;
            return ok;
        };

        Check(tick_clock(), "退休时钟预热提交必须成功（失败即缺陷）");

        // 在飞窗口自身也要预热：观测队列的 fence 环与命令池是懒创建的常驻设施，
        // 若留给 R1 触发，就会永久落在 tracked_r1 之外，令「回到基线」判据失真。
        {
            InflightWindow warm;
            if (Check(warm.Open(probe), "在飞设施预热必须成功"))
            {
                Check(WaitProven(*probe.obs_queue, warm.token), "预热在飞提交必须被证明完成");
                warm.Close(probe, true);
            }
        }

        auto pump_retire = [&](int extra_rounds)
        {
            for (int i = 0; i < int(kTextureRetireEpochDelay) + extra_rounds; ++i)
            {
                Check(tick_clock(), "凭据泵：推进退休时钟的空提交必须成功");
                tm->UpdateUploadQueue();
            }
        };

        /// 上传一张 16x16 纹理并包成 scoped 资产句柄（不读盘、不入文件名去重表）。
        auto make_asset = [&](const char *name, const uint32_t seed,
                              Texture **out_tex, TextureHandle *out_handle) -> bool
        {
            static uint32_t px[16 * 16];
            FillPattern(px, 16 * 16, seed);

            UploadRecord rec;
            const uint64_t id = tm->CreateTexture2DAsync(
                MakeRGBA8TCI(px, 16, 16, name), UploadPriority::High, 0, OnUpload, &rec);
            if (!Check(id != 0, "异步上传必须返回非零任务号"))
                return false;
            if (!Check(pump_until(rec, 100), "异步上传必须在有界泵内完成"))
                return false;
            if (!Check(rec.calls == 1 && rec.state == UploadTaskState::Completed && rec.texture,
                       "上传完成回调必须恰好一次且交付纹理"))
                return false;

            *out_tex = rec.texture;
            *out_handle = tm->WrapTextureAsset(*out_tex);
            return Check(out_handle->IsValid(), "WrapTextureAsset 必须产出有效 scoped 句柄");
        };

        // ── R1 fail-closed 负例 + 在飞受理 + 管理器级证明后归还 ─────────────────
        {
            const size_t tracked_r1 = device->GetTrackedObjectCount();
            const uint32_t pool_chunks_r1 = device->GetMemoryPool() ? device->GetMemoryPool()->GetStats().live_chunks : 0;
            const int    assets_r1  = tm->GetTextureAssetCount();
            const auto   stats_r1   = tm->GetTextureRetirementStats();

            Texture      *tex1 = nullptr;
            TextureHandle h1;
            if (!make_asset("RH11_TEX_R1", 0x1111u, &tex1, &h1))
            {
                Check(close_terminal(), "上下文必须关闭到终态（R1 建资产失败退出路径）");
                return;
            }

            Check(tm->ResolveTextureAsset(h1) != nullptr, "新建句柄必须可解析出壳体");
            Check(tm->GetTextureAssetCount() == assets_r1 + 1, "包壳后运行期资产计数必须 +1");
            Check(tm->FindTextureAssetHandleByTexture(tex1).IsValid(),
                  "按纹理本体反查必须命中刚包好的句柄");

            InflightWindow win;
            if (!win.Open(probe))
            {
                win.Close(probe, false);
                Check(close_terminal(), "上下文必须关闭到终态（R1 在飞窗口失败退出路径）");
                return;
            }
            const GpuSubmissionToken token = win.token;

            // 负例一：无效句柄。
            Check(!tm->RetireTextureAsset(TextureHandle(), token, "rh11-neg-invalid-handle"),
                  "无效句柄必须拒绝受理");

            // 负例二：无有效凭据（fail-closed，绝不静默销毁）。
            const GpuSubmissionToken no_token;
            Check(!no_token.IsValid(), "默认构造的凭据必须无效");
            Check(!tm->RetireTextureAsset(h1, no_token, "rh11-neg-no-token"),
                  "无有效凭据必须拒绝受理");

            // 负例三：壳体在途（异步请求索引命中）。
            constexpr uint64_t kRequestId = 0x5151A1A1ull;
            Check(tm->MarkTextureAssetAsyncRequested(h1, kRequestId),
                  "标记壳体在途必须成功（负例前置）");
            Check(tm->GetTextureAssetAsyncRequestCount() == 1, "在途请求计数必须为 1");
            Check(tm->ResolveTextureAsset(tm->FindTextureAssetByRequest(kRequestId)) != nullptr,
                  "按请求号反查必须解析出同一壳体");
            Check(!tm->RetireTextureAsset(h1, token, "rh11-neg-async-inflight"),
                  "在途壳体必须拒绝受理（迟到回调会踩空）");

            Check(tm->ResolveTextureAsset(h1) != nullptr, "三次拒绝后句柄身份必须仍然有效");
            Check(tm->GetTextureAssetCount() == assets_r1 + 1, "三次拒绝后资产计数不得变化");
            Check(tm->PendingTextureRetirementCount() == 0, "三次拒绝后不得产生退休条目");
            Check(tm->ClearTextureAssetAsyncRequest(h1), "清除在途标记必须成功");
            Check(tm->GetTextureAssetAsyncRequestCount() == 0, "清除后在途请求计数必须归零");

            // 口径边界：GetTextureRetirementStats() 取的是「延迟退休队列」的统计；
            // 三类拒绝都发生在环内（环自有 rejected_token/rejected_stale 计数，未经
            // 生产 API 暴露）⇒ 拒绝不得让任何队列级计数发生变化。
            const auto stats_neg = tm->GetTextureRetirementStats();
            Check(stats_neg.total_enqueued == stats_r1.total_enqueued,
                  "拒绝路径不得入队");
            Check(stats_neg.pending_count == stats_r1.pending_count,
                  "拒绝路径不得留下待证明条目");
            Check(stats_neg.rejected_no_token == stats_r1.rejected_no_token
                      && stats_neg.rejected_capacity == stats_r1.rejected_capacity
                      && stats_neg.rejected_reservation == stats_r1.rejected_reservation
                      && stats_neg.rejected_binding == stats_r1.rejected_binding
                      && stats_neg.rejected_commit_injected == stats_r1.rejected_commit_injected,
                  "环内拒绝不得计入队列级拒绝统计（两套 Stats 口径不同）");

            // ── C03 用途证据门（c03-texture-evidence-gate）──────────────────
            //
            // 纹理的已登记用途来自渲染目标附件/回读来源。有在飞用途时必须拒绝退休，
            // 且拒绝不得改变任何状态；用途收口（覆盖完整 + 无持有）后才放行。
            {
                ResourceUseIndex evidence_index;
                const ResourceIdentity tex_identity = MakeResourceIdentity(tex1->GetHandle());

                Check(IsUsableResourceIdentity(tex_identity),
                      "C03 纹理本体身份必须可用于证据查询");

                Check(evidence_index.DeclareFullCoverage(tex_identity),
                      "C03 覆盖声明必须成功（前置）");

                tm->SetTextureUseIndexProvider(&evidence_index,
                    [](void *user) -> ResourceUseIndexAccess
                    {
                        return ResourceUseIndexAccess(static_cast<ResourceUseIndex *>(user));
                    });

                // ① 登记一条在飞用途 ⇒ Pending ⇒ 必须拒绝退休。
                {
                    ResourceUseSet      set;
                    UseSetReservation   reservation;
                    CommandOwner        owner{};

                    owner.id         = 0xC03C03u;
                    owner.generation = 1;

                    Check(set.Open(owner, 8u, true, "c03-texture-gate"), "C03 用途集合必须可打开");
                    set.BindUseIndex(&evidence_index);
                    Check(set.BeginRecording().Ok(), "C03 必须进入录制");

                    ResourceLease lease;
                    lease.Clear();
                    Check(set.AddUse(tex_identity, ResourceUsage::Read, lease).Ok(),
                          "C03 用途必须登记到索引");

                    UseIndexReport probe_report;
                    Check(evidence_index.Query(tex_identity, probe_report) == UseIndexVerdict::Pending,
                          "C03 有在飞用途必须判 Pending");

                    Check(!tm->RetireTextureAsset(h1, token, "c03-texture-pending"),
                          "C03 有在飞用途的纹理必须拒绝退休");
                    Check(tm->ResolveTextureAsset(h1) != nullptr,
                          "C03 拒绝后句柄身份必须仍然有效");
                    Check(tm->PendingTextureRetirementCount() == 0,
                          "C03 拒绝不得留下退休条目");

                    // ② 停在录制态、未提交 ⇒ 仍是 Pending（可重提交）⇒ 继续拒绝。
                    Check(!tm->RetireTextureAssetOnQuiesce(h1, true, "c03-texture-recorded"),
                          "C03 已录制未提交同样不得由静默放行");

                    // ③ 所有者确认丢弃 ⇒ 用途收口 ⇒ 允许退休。
                    Check(set.RequestDiscard("c03-texture-discard").Ok(),
                          "C03 丢弃请求必须受理");
                    Check(set.ConfirmDiscard(owner, "c03-texture-discard").Ok(),
                          "C03 丢弃必须由所有者确认");

                    UseIndexReport after_report;
                    const UseIndexVerdict after = evidence_index.Query(tex_identity, after_report);
                    Check(after == UseIndexVerdict::Empty || after == UseIndexVerdict::Complete,
                          "C03 丢弃后裁决必须落回 Empty/Complete");
                }

                tm->SetTextureUseIndexProvider(nullptr, nullptr);
            }

            // 在飞受理：身份此刻失效，壳体保留到证明完成。
            Check(tm->RetireTextureAsset(h1, token, "rh11-texture-inflight"),
                  "持有效在飞凭据必须受理成功");
            Check(tm->ResolveTextureAsset(h1) == nullptr, "受理后句柄身份必须立刻失效");
            Check(!tm->FindTextureAssetHandleByTexture(tex1).IsValid(),
                  "受理后按本体反查必须落空");
            Check(tm->GetTextureAssetCount() == assets_r1, "受理后运行期资产计数必须回落");
            Check(tm->PendingTextureRetirementCount() == 1, "受理后必须恰有一个待证明条目");
            Check(device->GetTrackedObjectCount() == win.objs_open,
                  "受理壳体不得销毁物理纹理（VkImage 仍归 TextureManager 所有）");

            Check(tm->PumpTextureRetirement(nullptr) == 0, "空 oracle 绝不归还任何壳体");
            Check(tm->PendingTextureRetirementCount() == 1, "未证明时条目必须保留");

            Check(WaitProven(*probe.obs_queue, token), "在飞提交必须在有界等待内被证明完成");
            win.Close(probe, true);
            const size_t after_win = device->GetTrackedObjectCount();

            TrackerCompletionOracle oracle(device->GetSubmissionTracker());
            Check(tm->PumpTextureRetirement(&oracle) == 1, "证明完成后必须恰好归还一个壳体");
            Check(tm->PendingTextureRetirementCount() == 0, "归还后待证明条目必须归零");
            Check(tm->PumpTextureRetirement(&oracle) == 0, "重复泵必须返回 0");
            Check(device->GetTrackedObjectCount() == after_win,
                  "壳体归还同样不得销毁物理纹理（两条链独立）");

            const auto stats_r1b = tm->GetTextureRetirementStats();
            Check(stats_r1b.total_enqueued == stats_r1.total_enqueued + 1, "受理必须入队一次");
            Check(stats_r1b.total_released == stats_r1.total_released + 1, "证明后必须归还一次");
            Check(stats_r1b.pending_count == 0, "统计口径的待证明数必须归零");

            // 物理链：本体卸载 + 退休时钟水位到达后才真删。
            TextureManagerTestAccess::Destroy(*tm, tex1);
            pump_retire(2);
            {
                const uint32_t pool_chunks_now = device->GetMemoryPool() ? device->GetMemoryPool()->GetStats().live_chunks : 0;
                const size_t allowed = tracked_r1 + (pool_chunks_now > pool_chunks_r1 ? pool_chunks_now - pool_chunks_r1 : 0);
                Check(device->GetTrackedObjectCount() <= allowed,
                      "本体卸载并推进水位后，轮次追踪数必须回到基线（允许显存池新增的空闲缓存 Chunk）");
            }
        }

        // ── R2 生产接线：Destory 泊入请求簿 → 派发受理 → 帧级泵归还 ─────────────
        {
            const size_t tracked_r2 = device->GetTrackedObjectCount();
            CredentialRetireBook *book = graphics->GetCredentialRetireBook();
            if (!Check(book != nullptr, "上下文必须自带凭据退休请求簿"))
            {
                Check(close_terminal(), "上下文必须关闭到终态（请求簿缺失退出路径）");
                return;
            }
            const int parked_r2 = book->PendingCount();

            Texture      *tex2 = nullptr;
            TextureHandle h2;
            if (!make_asset("RH11_TEX_R2", 0x2222u, &tex2, &h2))
            {
                Check(close_terminal(), "上下文必须关闭到终态（R2 建资产失败退出路径）");
                return;
            }

            TextureManagerTestAccess::Destroy(*tm, tex2);
            Check(book->PendingCount() == parked_r2 + 1,
                  "本体卸载必须把壳体句柄泊入凭据退休请求簿");
            Check(book->TextureAssetRequests().GetCount() >= 1, "泊入的必须是纹理资产列");
            Check(tm->ResolveTextureAsset(h2) != nullptr, "泊入不等于受理：身份此刻仍有效");
            Check(tm->PendingTextureRetirementCount() == 0, "泊入阶段不得产生退休条目");

            InflightWindow win2;
            if (!win2.Open(probe))
            {
                win2.Close(probe, false);
                Check(close_terminal(), "上下文必须关闭到终态（R2 在飞窗口失败退出路径）");
                return;
            }

            Check(graphics->DispatchCredentialRetires(win2.token) >= 1,
                  "生产派发必须受理泊入的纹理壳体");
            Check(book->PendingCount() == parked_r2, "派发后请求簿必须清空该条目");
            Check(tm->ResolveTextureAsset(h2) == nullptr, "派发受理后身份必须失效");
            Check(tm->PendingTextureRetirementCount() == 1, "派发受理后必须恰有一个待证明条目");
            Check(graphics->PumpAssetRetirement() == 0, "未证明时帧级泵绝不归还");

            Check(WaitProven(*probe.obs_queue, win2.token), "R2 在飞提交必须被证明完成");
            win2.Close(probe, true);

            Check(graphics->PumpAssetRetirement() >= 1, "证明后帧级泵必须归还壳体");
            Check(tm->PendingTextureRetirementCount() == 0, "帧级归还后待证明条目必须归零");
            Check(graphics->PumpAssetRetirement() == 0, "重复帧级泵必须返回 0");

            pump_retire(2);
            Check(device->GetTrackedObjectCount() == tracked_r2,
                  "R2 物理纹理与壳体全部兑现后必须回到轮次基线");
        }

        // ── R3 物理阈值只认提交计数：空转 Update 不推进回收 ─────────────────────
        {
            const size_t tracked_r3 = device->GetTrackedObjectCount();

            Texture      *tex3 = nullptr;
            TextureHandle h3;
            if (!make_asset("RH11_TEX_R3", 0x3333u, &tex3, &h3))
            {
                Check(close_terminal(), "上下文必须关闭到终态（R3 建资产失败退出路径）");
                return;
            }
            Check(tm->RetireTextureAsset(h3, GpuSubmissionToken(), "rh11-r3-no-token") == false,
                  "R3 无凭据同样必须拒绝（跨轮一致性）");

            const size_t pinned = device->GetTrackedObjectCount();
            TextureManagerTestAccess::Destroy(*tm, tex3);

            for (int i = 0; i < 6; ++i)
            {
                device->WaitIdle();
                tm->UpdateUploadQueue();
            }
            Check(device->GetTrackedObjectCount() == pinned,
                  "空转 UpdateUploadQueue 不得推进物理回收（阈值只认已成功提交计数）");

            pump_retire(2);
            Check(device->GetTrackedObjectCount() == tracked_r3,
                  "推进真实提交水位后物理纹理必须真销毁并回到轮次基线");
        }

        // ── R4 材质行可达性：材质采样路径的退休证据来自行本身（c24d）─────────────
        //
        // 为什么这条证据必须存在：bindless 材质采样是着色器按材质纹理行号间接寻址，
        // CPU 在录制期无法枚举一次 draw 采了哪几张图 ⇒ 无法登记成命令单元用途
        // （用途集合另有 48 槽编译期硬上限，真实场景远超此数）。因此「这张图还有没有
        // 人在用」只能去问行本身。
        {
            BindlessTextureManager *bindless = graphics->GetBindlessTextureManager();
            SSBOBufferRegistry     *ssbo     = graphics->GetSSBOBufferRegistry();

            if (!Check(bindless != nullptr && ssbo != nullptr,
                       "R4 绑定式纹理管理器与 SSBO 注册表必须就绪（失败即缺陷）"))
            {
                Check(close_terminal(), "上下文必须关闭到终态（R4 设施缺失退出路径）");
                return;
            }

            Texture      *tex5 = nullptr;
            TextureHandle h5;
            if (!make_asset("RH11_TEX_R4", 0x4141u, &tex5, &h5))
            {
                Check(close_terminal(), "上下文必须关闭到终态（R4 建资产失败退出路径）");
                return;
            }

            ::hgl::mtl::ResolvedMaterial                     definition;
            ::hgl::mtl::MaterialTextureReferenceLayout       layout;
            MakeTextureRowDefinition(definition, layout);

            MaterialTextureConfigurationAllocation allocation{};
            if (!Check(ssbo->AcquireMaterialTextureConfiguration(definition, layout, allocation),
                       "R4 必须能为材质申请一行纹理引用配置"))
            {
                Check(close_terminal(), "上下文必须关闭到终态（R4 申请行失败退出路径）");
                return;
            }

            // 基线取在「行池已就位、本轮纹理尚未建立」处：行池的 GPU 缓冲是常驻设施，
            // 不属于本轮，而纹理与其全部 GPU 对象必须在轮末完全兑现。
            const size_t tracked_r4 = device->GetTrackedObjectCount();

            const uint32_t tex_handle = bindless->RegisterTexture(tex5);
            Check(tex_handle != 0, "R4 纹理必须能取得 bindless 句柄");
            Check(bindless->GetTextureHandle(tex5->GetUniqueID()) == tex_handle,
                  "R4 本体正向取句柄必须命中（退休侧唯一入口）");

            // 前置负向：行还没写 ⇒ 不得凭空判成被引用（否则所有纹理都退不了休）。
            Check(!ssbo->IsTextureHandleReferenced(tex_handle),
                  "R4 未写入材质行时注册表必须判为未引用");
            Check(!tm->HasLiveMaterialTextureReferences(tex5),
                  "R4 未写入材质行时不得判为被引用");

            const ::hgl::mtl::MaterialTextureReference refs[2] = {
                { tex_handle, 0u },
                { 0u,         0u }
            };
            if (!Check(ssbo->WriteMaterialTextureConfiguration(allocation, refs, 2),
                       "R4 材质纹理行整行写入必须成功"))
            {
                Check(close_terminal(), "上下文必须关闭到终态（R4 写行失败退出路径）");
                return;
            }

            Check(ssbo->IsTextureHandleReferenced(tex_handle),
                  "R4 行里写入句柄后注册表必须判为被引用");
            Check(tm->HasLiveMaterialTextureReferences(tex5),
                  "R4 行引用后纹理侧必须判为有活引用");

            // 退休门必须挡住：行还指着这张图，收走它就是在飞提交按行号采已释放图像。
            InflightWindow win4;
            if (!win4.Open(probe))
            {
                win4.Close(probe, false);
                Check(close_terminal(), "上下文必须关闭到终态（R4 在飞窗口失败退出路径）");
                return;
            }

            Check(!tm->RetireTextureAsset(h5, win4.token, "rh11-row-referenced"),
                  "R4 材质行仍引用时必须拒绝受理（行可达性证据）");
            Check(tm->ResolveTextureAsset(h5) != nullptr, "R4 拒绝后句柄身份必须仍然有效");
            Check(tm->PendingTextureRetirementCount() == 0, "R4 拒绝后不得产生退休条目");

            if (!Check(WaitProven(*probe.obs_queue, win4.token), "R4 在飞提交必须被证明完成"))
            {
                win4.Close(probe, false);
                Check(close_terminal(), "上下文必须关闭到终态（R4 在飞证明失败退出路径）");
                return;
            }
            win4.Close(probe, true);

            // 行凭据退休 + 收割 ⇒ 行不再指着这张图 ⇒ 退休门放行。
            Check(ssbo->NoteMaterialTextureConfigurationReferenced(allocation, 1),
                  "R4 行触碰记账必须受理（凭据退休前置）");
            Check(ssbo->RetireMaterialTextureConfigurationByEvidence(allocation),
                  "R4 行凭据退休必须受理");
            ssbo->CollectRetiredMaterialTextureConfigurations(UINT64_MAX);

            Check(!ssbo->IsTextureHandleReferenced(tex_handle),
                  "R4 行收割后注册表必须判为未引用");
            Check(!tm->HasLiveMaterialTextureReferences(tex5),
                  "R4 行收割后不得再判为被引用");

            InflightWindow win5;
            if (!win5.Open(probe))
            {
                win5.Close(probe, false);
                Check(close_terminal(), "上下文必须关闭到终态（R4 放行窗口失败退出路径）");
                return;
            }

            Check(tm->RetireTextureAsset(h5, win5.token, "rh11-row-released"),
                  "R4 行收割后退休必须受理（行可达性已解除）");
            if (!Check(WaitProven(*probe.obs_queue, win5.token), "R4 放行在飞提交必须被证明完成"))
            {
                win5.Close(probe, false);
                Check(close_terminal(), "上下文必须关闭到终态（R4 放行证明失败退出路径）");
                return;
            }
            win5.Close(probe, true);

            Check(graphics->PumpAssetRetirement() >= 1, "R4 证明后帧级泵必须归还壳体");

            TextureManagerTestAccess::Destroy(*tm, tex5);
            pump_retire(2);

            // 泄漏判据用「不得高于基线」而不是「必须精确等于」：本轮泵动同时会收割
            // 早前轮次遗留的延迟视图，计数可能比基线更低（那是回收而非泄漏）。
            // 纹理本体 + 图像 + 视图都是正数成本 ⇒ 真泄漏必然把计数推到基线之上。
            const size_t tracked_end = device->GetTrackedObjectCount();
            GLogInfo(u8"[RH11-R4] tracked baseline=%zu now=%zu",
                     tracked_r4, tracked_end);
            Check(tracked_end <= tracked_r4,
                  "R4 纹理完全兑现后 GPU 对象计数不得高于本轮基线（不得泄漏）");
        }

        // ── R5 关闭期收敛：已受理未手工泵的条目由关闭期资产收敛泵兑现 ───────────
        {
            Texture      *tex4 = nullptr;
            TextureHandle h4;
            if (!make_asset("RH11_TEX_R5", 0x4444u, &tex4, &h4))
            {
                Check(close_terminal(), "上下文必须关闭到终态（R5 建资产失败退出路径）");
                return;
            }

            InflightWindow win3;
            if (!win3.Open(probe))
            {
                win3.Close(probe, false);
                Check(close_terminal(), "上下文必须关闭到终态（R5 在飞窗口失败退出路径）");
                return;
            }

            Check(tm->RetireTextureAsset(h4, win3.token, "rh11-close-converge"),
                  "R5 在飞受理必须成功");
            Check(tm->PendingTextureRetirementCount() == 1, "R5 受理后必须留一个待证明条目");
            Check(WaitProven(*probe.obs_queue, win3.token), "R5 在飞提交必须被证明完成");
            win3.Close(probe, true);

            // 刻意不手工泵：关闭期资产收敛泵必须自己兑现，且早于模块销毁。
            Check(close_terminal(), "带未兑现退休条目的上下文必须关闭到终态");
            Check(graphics && graphics->IsClosed(), "上下文必须处于已关闭状态");
        }
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextureRetireGPU"));

    Probe probe;
    if (!probe.Setup())
    {
        probe.Teardown();
        Skip("建不出真实 Vulkan 设备（窗口/实例/设备任一环失败），纹理凭据退休真机链未验证");
        return 0;
    }

    Run(probe);
    probe.Teardown();

    Check(probe.validation_errors == 0u, "全程不得产生任何 Vulkan 验证层错误");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestTextureRetireGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestTextureRetireGPU: %d 项中 %d 项失败 ===", g_checks, g_failed);
    return 1;
}