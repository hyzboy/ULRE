/**
 * rh11-geometry-buffer-pool：共享顶点池（GeometryBufferPool）子范围退休的真机验收。
 *
 * 验收的是生产链本身：GeometryManager::CreateGeometryBufferPool → SetRetireClockQueue
 * → 几何销毁时按提交序号推迟归还 → AcquireIB/AcquireVertexAttribBuffer 复用前按已证明水位线回收。
 *
 * 断言（每项都可由实现回退造成红灯）：
 *   V1 新池必须继承模块级退休时钟（帧泵之前创建的池也要有证据来源）。
 *   V2 提交序号非零时，销毁几何不得立刻把子范围交回可复用池。
 *   V3 未证明完成前，同尺寸新几何不得复用刚退休的子区间（复用点=覆盖点）。
 *   V4 队列身份缺失时，任何水位都不构成证明：不得放行。
 *   V5 同一队列的完成证明覆盖该序号后，挂起项才交回 allocator。
 *
 * 诚实边界：只验证子范围分配账目与证据口径，不构造 GPU 真实读取被覆盖区间
 * （需要真实绘制在飞 + 内容校验）；该内容级验证仍属未覆盖项。
 */

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/geo/GeometryBufferPool.h>
#include <hgl/scene/geo/VKGeometryData.h>
#include <hgl/scene/geo/detail/GeometryDataLifecycleAccess.h>
#include <hgl/platform/Window.h>
#include <hgl/type/Smart.h>
#include <hgl/time/Time.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"

#include <cstdint>
using namespace hgl::render;
using namespace hgl::render::vulkan;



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

    constexpr VkDeviceSize kPoolVboSize = 4096;
    constexpr VkDeviceSize kPoolIboSize = 4096;
    constexpr uint32       kVertexCount = 64;

    struct Probe
    {
        Window                                 *win       = nullptr;
        Instance                         *inst      = nullptr;
        Device                           *device    = nullptr;
        hgl::render::vulkan::Queue                            *obs_queue = nullptr;
        vk_validation_test::ValidationCountOut *validation      = nullptr;
        uint32_t                                validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();
            win = CreateRenderWindow(OS_TEXT("TestGeometryBufferPoolLifecycleGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();
            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestGeometryBufferPoolLifecycleGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            obs_queue = device->CreateQueue(ObjectNameBuilder("GeometryBufferPoolObsQueue"), 4);
            return obs_queue != nullptr;
        }

        void Teardown()
        {
            if (device && device->AreAdmissionsOpen())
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
            if (validation)
                validation_errors = validation->TotalErrors();
            if (inst)
            {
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

    /// 发一条空命令，让队列的提交序号非零（GetRetireEpoch 在序号为 0 时拒绝给证据）。
    /// 刻意**不等待完成**：只有「序号已存在、完成证明尚未覆盖」才能区分推迟与立刻归还。
    /// 命令缓冲的所有权交给调用方：pending 状态下的 VkCommandBuffer 不得释放。
    bool SubmitWithoutWaiting(Probe &p, GpuSubmissionToken &out_token, RenderCmdBuffer *&out_cmd)
    {
        RenderCmdBuffer *cmd = p.device->CreateRenderCommandBuffer(
            ObjectNameBuilder("GeometryBufferPoolProbeCmd"));
        if (!Check(cmd != nullptr, "探针命令缓冲必须创建成功"))
            return false;

        bool ok = false;
        if (Check(cmd->Begin(), "探针命令缓冲必须可开始录制")
            && Check(cmd->End(), "探针命令缓冲必须可结束录制"))
        {
            const SubmitResult res = p.obs_queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
            if (Check(res.IsSubmitted(), "探针提交必须成功"))
            {
                out_token = res.token;
                out_cmd   = cmd;
                ok        = true;
            }
        }

        if (!ok)
            delete cmd;

        return ok;
    }

    void RunGeometryBufferPoolLifecycle(Probe &p)
    {
        hgl::AutoDelete<GraphicsContext> graphics{ new GraphicsContext(p.device) };

        auto close_terminal = [&p, &graphics]() -> bool
        {
            if (p.device)
            {
                DeviceCloseReport step;
                (void)p.device->PrepareCloseGate(DeviceClosePolicy::Default());
                (void)p.device->CloseStopAdmissions(step);
                (void)p.device->CloseResolveRecorded(step);
                (void)p.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step);
                (void)p.device->CloseQuiesce(step);
            }

            for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
                graphics->Close();

            if (graphics->IsClosed())
                return true;

            const DeviceCloseReport &report = graphics->GetCloseReport();
            GLogError(u8"rh11-geometry-buffer-pool 关闭未到终态：status=%d stage=%d，丢弃所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        if (!Check(graphics->Initialize(), "GraphicsContext 初始化必须完成（失败即缺陷，不算环境跳过）"))
        {
            close_terminal();
            return;
        }

        GeometryManager *gm = graphics->GetGeometryManager();
        if (!Check(gm != nullptr, "初始化后必须能取得 GeometryManager"))
        {
            close_terminal();
            return;
        }

        hgl::render::vulkan::Queue *queue = p.obs_queue;

        // V1：时钟先于池绑定 ⇒ 新池必须继承，不能落在「无证据来源」状态。
        gm->SetRetireClockQueue(queue);

        const GeometryVertexFormat format{ { VertexSemantic::Position, VF_V3F } };
        GeometryBufferPool *pool = gm->CreateGeometryBufferPool(format);

        if (!Check(pool != nullptr, "共享顶点池必须创建成功"))
        {
            close_terminal();
            return;
        }

        Check(pool->GetRetireClockQueue() == queue,
              "V1 新建池必须继承模块级退休时钟（否则帧泵前销毁的几何会立刻复用）");

        if (!Check(pool->Init(kPoolVboSize, kPoolIboSize, IndexType::U32), "共享顶点池必须初始化成功")
            || !Check(gm->GetRetireClockQueue() == queue, "V1b 模块级时钟必须保持绑定"))
        {
            close_terminal();
            return;
        }

        GpuSubmissionToken token;
        RenderCmdBuffer   *probe_cmd = nullptr;
        if (!SubmitWithoutWaiting(p, token, probe_cmd))
        {
            close_terminal();
            return;
        }

        Check(queue->GetSubmitCount() > 0, "V2a 前置：队列必须已有提交序号");
        Check(queue->GetProvenCompletedSerial() < queue->GetSubmitCount(),
              "V2b 前置：完成证明尚未覆盖最后一次提交（否则无法区分推迟与立刻归还）");

        GeometryData *first = CreateGeometryData(pool, format, kVertexCount);
        if (!Check(first != nullptr && first->GetGeometryBufferPool() != nullptr, "第一个几何必须取得完整子范围"))
        {
            close_terminal();
            return;
        }

        const int32_t first_offset = first->GetVertexOffset();
        Check(pool->PendingRangeCount() == 0, "V2c 前置：尚未销毁时不得有挂起项");

        hgl::scene::GeometryDataLifecycleAccess::Destroy(first);

        // V2：有提交序号但没有完成证明 ⇒ 必须推迟，不得立刻交回。
        Check(pool->PendingRangeCount() > 0,
              "V2 提交序号非零时销毁几何必须推迟归还子范围");

        // V3：复用点就是覆盖点 —— 未证明完成前，同尺寸新几何不得拿到同一区间。
        GeometryData *second = CreateGeometryData(pool, format, kVertexCount);
        if (!Check(second != nullptr && second->GetGeometryBufferPool() != nullptr, "第二个几何必须取得子范围"))
        {
            close_terminal();
            return;
        }

        Check(second->GetVertexOffset() != first_offset,
              "V3 未证明完成前不得复用刚退休的同一子区间");
        Check(pool->PendingRangeCount() > 0, "V3b 未证明完成时挂起项必须继续保留");

        // V4：队列身份缺失 ⇒ 任何水位都不构成证明。
        pool->SetRetireClockQueue(nullptr);
        Check(pool->CollectRetiredRanges(UINT64_MAX - 1) == 0 && pool->PendingRangeCount() > 0,
              "V4 没有队列身份时任何水位都不得放行挂起项");
        pool->SetRetireClockQueue(queue);

        // V5：同一队列的完成证明覆盖该序号后，才交回 allocator。
        if (!Check(WaitProven(*queue, token), "V5a 前置：探针提交必须能拿到完成证明"))
        {
            close_terminal();
            return;
        }

        const uint64_t proven = queue->GetProvenCompletedSerial();
        if (!Check(proven > 0, "V5b 前置：完成水位必须已推进"))
        {
            delete probe_cmd;
            close_terminal();
            return;
        }

        delete probe_cmd;
        probe_cmd = nullptr;

        const uint32_t released = gm->CollectRetiredRanges(proven);
        Check(released > 0, "V5 完成证明覆盖后必须归还挂起子范围");
        Check(pool->PendingRangeCount() == 0, "V5c 归还后不得残留挂起项");

        // V7：闭环 —— 归还后同尺寸新几何必须能拿回**原区间**，证明挂起项真的
        // 回到了 allocator，而不是只把计数清零。
        {
            GeometryData *third = CreateGeometryData(pool, format, kVertexCount);

            if (!Check(third != nullptr && third->GetGeometryBufferPool() != nullptr,
                       "V7 归还后第三个几何必须取得子范围"))
            {
                delete probe_cmd;
                close_terminal();
                return;
            }

            Check(third->GetVertexOffset() == first_offset,
                  "V7 完成证明归还后，同尺寸几何必须复用被释放的原区间");
            Check(pool->PendingRangeCount() == 0, "V7b 复用不得产生新的挂起项");

            hgl::scene::GeometryDataLifecycleAccess::Destroy(third);
        }

        // V6：没有证据来源时不得假装有阈值（立刻归还，而不是挂成永久等待）。
        //   这是「未绑定时钟 / 零提交」两种真实起点的唯一正确口径：拿不出阈值就
        //   退回历史行为（立刻归还），绝不返回一个「看起来像证据」的序号。
        {
            pool->SetRetireClockQueue(nullptr);
            Check(pool->GetRetireEpoch() == UINT64_MAX,
                  "V6a 未绑定时钟时 GetRetireEpoch 必须返回 UINT64_MAX（无证据来源）");

            pool->SetRetireClockQueue(queue);
            Check(pool->GetRetireEpoch() != UINT64_MAX,
                  "V6b 已绑定且有提交的队列必须给出可用阈值");
        }

        // V6c：队列从未提交过 ⇒ 同样没有可证明的覆盖关系。
        {
            hgl::render::vulkan::Queue *fresh = p.device->CreateQueue(
                ObjectNameBuilder("V6FreshQueue"), 2);
            if (Check(fresh != nullptr, "V6c 前置：必须能创建未提交过的新队列"))
            {
                Check(fresh->GetSubmitCount() == 0,
                      "V6c 前置：新队列提交序号必须为 0");

                pool->SetRetireClockQueue(fresh);
                Check(pool->GetRetireEpoch() == UINT64_MAX,
                      "V6c 提交序号为 0 时 GetRetireEpoch 必须返回 UINT64_MAX"
                      "（零提交不构成证明）");

                pool->SetRetireClockQueue(queue);
                hgl::scene::GeometryDataLifecycleAccess::Destroy(fresh);
            }
        }

        // V6d：无证据来源时销毁几何必须**立刻**归还子范围（不得挂起）。
        {
            pool->SetRetireClockQueue(nullptr);

            GeometryData *immediate = CreateGeometryData(pool, format, kVertexCount);
            if (Check(immediate != nullptr && immediate->GetGeometryBufferPool() != nullptr,
                      "V6d 无证据来源时几何仍必须能装配（装配与退休是两件事）"))
            {
                const uint32_t pending_before = pool->PendingRangeCount();
                hgl::scene::GeometryDataLifecycleAccess::Destroy(immediate);

                Check(pool->PendingRangeCount() == pending_before,
                      "V6d 无证据来源时销毁几何必须立刻归还（不得挂成永久等待）");
            }

            pool->SetRetireClockQueue(queue);
        }

        // 收尾：几何与池都由管理器在关闭序列中回收，这里只归还借用。
        hgl::scene::GeometryDataLifecycleAccess::Destroy(second);

        Check(close_terminal(), "上下文必须关闭到终态");
        Check(p.validation_errors == 0, "全程不得出现 Vulkan validation 错误");
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGeometryBufferPoolLifecycleGPU"));

    Probe p;
    if (!p.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过共享顶点池真机验收");
        p.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    RunGeometryBufferPoolLifecycle(p);

    p.Teardown();

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestGeometryBufferPoolLifecycleGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestGeometryBufferPoolLifecycleGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
