/**
 * p8-enforce-boundary：生产接线下的「可执行接口边界」真机验收。
 *
 * 已存在的边界证据（TestBufferC03Evidence C28、TestResourceHolderRights H7/H9/H10/H12）
 * 都是在**测试夹具自己启用**守卫的注册表上做的。它们证明「守卫开启后行为正确」，
 * 但证明不了「生产配置确实开启了守卫」。若生产接线漏掉启用，那些用例仍会全绿，
 * 而真实运行时的跨线程访问照样是数据竞争。
 *
 * 本用例钉住的就是这个缺口，全部走生产路径（真实 GraphicsContext → BufferManager）：
 *   PG-1 生产接线必须启用拥有者线程守卫（GraphicsContext 初始化后即为真）。
 *   PG-2 异线程只读询问必须返回**保守值**（Count/LiveShareCount = UINT32_MAX、
 *        HasAny = true），并计入 ForeignThreadCallCount，不得假装「已归零」。
 *   PG-3 异线程显式发行份额必须被拒绝（不取得份额、不留下计数），拥有者线程
 *        随后仍能正常发行/归还。
 *   PG-4 上下文关闭必须达终态（边界拒绝不得把合法路径堵死）。
 */

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/platform/Window.h>
#include <hgl/thread/Thread.h>
#include <hgl/type/Smart.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestThreadTeardown.h"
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

    struct Probe
    {
        Window                                 *win       = nullptr;
        Instance                         *inst      = nullptr;
        Device                           *device    = nullptr;
        vk_validation_test::ValidationCountOut *validation      = nullptr;
        uint32_t                                validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();
            win = CreateRenderWindow(OS_TEXT("TestProductionBoundaryGuardGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();
            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestProductionBoundaryGuardGPU"), validation, &cili);
            if (!inst)
                return false;

            device = CreateRenderDevice(inst, win, nullptr);
            return device != nullptr;
        }

        void Teardown()
        {
            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }

            // 校验层归实例所有：销毁实例前取快照。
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

    /// 异线程只读询问：结果搬回拥有者线程断言（线程内不做 Check）。
    struct ForeignReadWorker : public hgl::Thread
    {
        ResourceHolderRegistry<BufferTag> *holders = nullptr;
        BufferHandle                       handle;

        uint32 count         = 0;
        uint32 live_shares   = 0;
        bool   has_any       = false;
        uint32 foreign_calls = 0;

        bool Execute() override
        {
            count         = holders->Count(handle);
            live_shares   = holders->LiveShareCount();
            has_any       = holders->HasAny(handle);
            foreign_calls = holders->ForeignThreadCallCount();
            return false;
        }
    };

    /// 异线程显式发行：必须被拒（不取得份额）。
    struct ForeignAcquireWorker : public hgl::Thread
    {
        BufferManager *bm = nullptr;
        BufferHandle   handle;
        bool           acquired = false;

        bool Execute() override
        {
            ResourceHolderShare<BufferTag> share;
            acquired = bm->AcquireBufferShare(handle, share);
            return false;
        }
    };

    void RunProductionBoundary(Probe &p)
    {
        hgl::AutoDelete<GraphicsContext> graphics{ new GraphicsContext(p.device) };

        auto close_terminal = [&graphics, &p]() -> bool
        {
            // 与 TestGeometryHoldsGPU 同一驱动口径：先按阶段推进设备关闭序列
            // （关准入 → 解析已录制 → 排空已提交 → 证明静默），再让上下文收尾。
            // 少了这几步，退休环永远拿不到完成凭据，上下文只能停在 Blocked。
            DeviceCloseReport step;
            (void)p.device->PrepareCloseGate(DeviceClosePolicy::Default());
            (void)p.device->CloseStopAdmissions(step);
            (void)p.device->CloseResolveRecorded(step);
            (void)p.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step);
            (void)p.device->CloseQuiesce(step);

            for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
                graphics->Close();

            if (graphics->IsClosed())
                return true;

            const DeviceCloseReport &report = graphics->GetCloseReport();
            GLogError(u8"p8-enforce-boundary 关闭未到终态：status=%d stage=%d，丢弃所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        if (!Check(graphics->Initialize(), "初始化必须完成（失败即缺陷，不算环境跳过）"))
        {
            close_terminal();
            return;
        }

        BufferManager *bm = graphics->GetBufferManager();
        ResourceHolderRegistry<BufferTag> *holders = bm ? bm->GetBufferHolders() : nullptr;

        if (!Check(bm != nullptr && holders != nullptr,
                   "初始化后必须取得 BufferManager 与份额注册表"))
        {
            close_terminal();
            return;
        }

        // ── PG-1：生产接线必须启用守卫 ──────────────────────────────────────
        Check(holders->IsOwnerThreadGuardEnabled(),
              "PG-1 生产接线必须启用拥有者线程守卫（否则跨线程访问仍是数据竞争）");
        Check(holders->ForeignThreadCallCount() == 0u,
              "PG-1 初始化阶段不应有异线程访问记录");

        // ── 前置：在拥有者线程建一个真实 IBO 并取一份份额 ────────────────
        const BufferHandle ibo = bm->CreateIndexBuffer(IndexType::U32, 16, nullptr,
                                               BufferAllocPolicy::Auto);
        if (!Check(ibo.IsValid(), "前置：拥有者线程必须能创建 IBO"))
        {
            close_terminal();
            return;
        }

        ResourceHolderShare<BufferTag> owner_share;
        Check(bm->AcquireBufferShare(ibo, owner_share),
              "前置：拥有者线程必须能取得份额");

        const uint32 owner_count = holders->Count(ibo);
        const uint32 owner_live  = holders->LiveShareCount();
        Check(owner_count == 1u, "前置：拥有者线程计数必须为 1");

        // ── PG-2：异线程只读询问必须保守，且被记账 ─────────────────────────
        const uint32 foreign_before = holders->ForeignThreadCallCount();
        {
            ForeignReadWorker worker;
            worker.holders = holders;
            worker.handle  = ibo;

            if (Check(worker.Start(), "PG-2 异线程必须能启动"))
            {
                hgl::test::WaitThreadOrExit(worker, "PG-2 异线程只读询问必须在限时内结束");

                Check(worker.count == UINT32_MAX,
                      "PG-2 异线程 Count 必须返回保守值 UINT32_MAX（不得报已归零）");
                Check(worker.live_shares == UINT32_MAX,
                      "PG-2 异线程 LiveShareCount 必须返回保守值 UINT32_MAX");
                Check(worker.has_any,
                      "PG-2 异线程 HasAny 必须保守返回 true");
                Check(worker.foreign_calls > foreign_before,
                      "PG-2 异线程访问必须计入 ForeignThreadCallCount（可诊断）");
            }
        }

        // 拒绝不得改变任何状态。
        Check(holders->Count(ibo) == owner_count,
              "PG-2 异线程询问不得改变拥有者线程可见的计数");
        Check(holders->LiveShareCount() == owner_live,
              "PG-2 异线程询问不得改变在世份额总数");

        // ── PG-3：异线程显式发行必须被拒绝 ────────────────────────────────
        {
            ForeignAcquireWorker worker;
            worker.bm     = bm;
            worker.handle = ibo;

            if (Check(worker.Start(), "PG-3 异线程必须能启动"))
            {
                hgl::test::WaitThreadOrExit(worker, "PG-3 异线程发行必须在限时内结束");

                Check(!worker.acquired,
                      "PG-3 异线程显式发行份额必须被拒绝（fail-closed）");
            }
        }

        Check(holders->Count(ibo) == owner_count,
              "PG-3 被拒绝的异线程发行不得留下份额计数");

        // 拥有者线程路径不得被边界堵死。
        {
            ResourceHolderShare<BufferTag> another;
            Check(bm->AcquireBufferShare(ibo, another),
                  "PG-3 拥有者线程发行不得被异线程拒绝影响");
            Check(holders->Count(ibo) == owner_count + 1u,
                  "PG-3 拥有者线程发行必须正常计数");
            Check(another.Release() == HolderReleaseStatus::Released,
                  "PG-3 拥有者线程归还必须成功（非最后一份）");
        }

        Check(owner_share.Release() == HolderReleaseStatus::ReleasedLast,
              "PG-3 最后一份归还必须可判定");
        Check(holders->Count(ibo) == 0u, "PG-3 全部归还后计数必须归零");
        Check(bm->ReleaseIBO(ibo) != BufferReleaseStatus::Failed,
              "PG-3 无在世份额时释放必须被受理");

        Check(close_terminal(), "PG-4 上下文必须关闭到终态");
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestProductionBoundaryGuardGPU"));

    Probe p;
    if (!p.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过生产边界真机验收");
        p.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    RunProductionBoundary(p);

    p.Teardown();

    Check(p.validation_errors == 0u, "全程不得出现 Vulkan validation 错误");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestProductionBoundaryGuardGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestProductionBoundaryGuardGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

