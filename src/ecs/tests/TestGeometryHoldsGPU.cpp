/**
 * rh11-geometry-holds：几何经 BufferManager 路径装配时「BDA 保活份额」的真机行为验收。
 *
 * 被验收的生产链：
 *   CreateGeometryData(BufferManager*, ...) → GeometryDataPrivateBufferBM::CreateVertexAttribBuffer
 *   → AcquireBufferShare（装配期保活）→ 几何析构归还份额 → Release(vab)
 *
 * 为什么必须用行为而不是源码契约：审计（p6-audit-geometry）确认代码「取不到份额就
 * 回滚、析构先还份额再释放」，但没有任何用例证明这些份额在生产路径上**真的**被
 * 取到并在销毁后归零 —— 若 AcquireBufferShare 因故总是失败，整条几何装配会退回
 * 「无保活」状态，而源码契约断言仍会通过。
 *
 * 断言：
 *   H1 几何装配成功后，其 VertexAttribBuffer 必须处于在册保活状态（注册表份额 +1）。
 *   H2 几何销毁后份额必须回到基线（不泄漏、不重复计数）。
 *   H3 再来一轮计数不漂移。
 *
 * 诚实边界：不构造 GPU 在飞读取（需要真实绘制 + 内容逐字节校验）；本用例只钉
 * 份额的在册/归还生命周期，与「在飞期间不得回收」的语义互补，不能互相替代。
 */

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/geo/VKGeometryData.h>
#include <hgl/scene/geo/detail/GeometryDataLifecycleAccess.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/platform/Window.h>
#include <hgl/type/Smart.h>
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
            win = CreateRenderWindow(OS_TEXT("TestGeometryHoldsGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();
            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestGeometryHoldsGPU"), validation, &cili);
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

    void RunGeometryHolds(Probe &p)
    {
        hgl::AutoDelete<GraphicsContext> graphics{ new GraphicsContext(p.device) };

        auto close_terminal = [&p, &graphics]() -> bool
        {
            DeviceCloseReport step;
            Check(p.device->PrepareCloseGate(DeviceClosePolicy::Default()).status != DeviceCloseStatus::Error, "设备预检门不得以 Error 结束");
            Check(p.device->CloseStopAdmissions(step), "关闭必须关闭提交准入");
            Check(p.device->CloseResolveRecorded(step), "关闭必须解析已录制命令单元");
            Check(p.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step), "关闭必须排空已提交工作");
            Check(p.device->CloseQuiesce(step), "关闭必须证明静默");

            for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
                graphics->Close();

            if (graphics->IsClosed())
                return true;

            const DeviceCloseReport &report = graphics->GetCloseReport();
            GLogError(u8"rh11-geometry-holds 关闭未到终态：status=%d stage=%d，丢弃所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        if (!Check(graphics->Initialize(), "GraphicsContext 初始化必须完成（失败即缺陷，不算环境跳过）"))
        {
            close_terminal();
            return;
        }

        BufferManager *bm = graphics->GetBufferManager();
        if (!Check(bm != nullptr, "初始化后必须能取得 BufferManager")
            || !Check(bm->GetBufferHolders() != nullptr, "BufferManager 必须已挂接份额注册表"))
        {
            close_terminal();
            return;
        }

        const GeometryVertexFormat format{ { VertexSemantic::Position, VF_V3F } };
        constexpr uint32_t kVertexCount = 64;

        const uint32_t baseline = bm->GetBufferHolders()->LiveShareCount();
        if (!Check(baseline != UINT32_MAX, "H1 前置：份额计数必须可判定（拥有者线程读取）"))
        {
            close_terminal();
            return;
        }

        GeometryData *geo = CreateGeometryData(bm, format, kVertexCount);
        if (Check(geo != nullptr, "H1 几何必须经 BufferManager 路径装配成功"))
        {
            // VertexAttribBuffer 由调用方按顶点语义逐个创建（GeometryCreater 走的就是这条），
            // 装配期保活份额正是在 CreateVertexAttribBuffer 内取得。InitVertexAttribBuffer 是它的公开入口。
            VertexAttribBuffer *vab = geo->InitVertexAttribBuffer(0, nullptr, AnsiString("GeoHoldsTest"));
            if (Check(vab != nullptr, "H1 VertexAttribBuffer 必须创建成功（取不到 VertexAttribBuffer 就无法验证保活）"))
            {
                Check(geo->GetVertexOffset() >= 0, "H1 几何必须取得 VertexAttribBuffer 子区间");
                Check(bm->GetBufferHolders()->LiveShareCount() == baseline + 1u,
                      "H1 装配成功的几何必须让 VertexAttribBuffer 处于在册保活状态（注册表份额 +1）");
            }

            hgl::scene::GeometryDataLifecycleAccess::Destroy(geo);

            Check(bm->GetBufferHolders()->LiveShareCount() == baseline,
                  "H2 几何销毁后保活份额必须回到基线（不泄漏）");

            GeometryData *again = CreateGeometryData(bm, format, kVertexCount);
            if (Check(again != nullptr, "H3 第二轮几何必须装配成功"))
            {
                VertexAttribBuffer *vab2 = again->InitVertexAttribBuffer(0, nullptr, AnsiString("GeoHoldsTest2"));
                Check(vab2 != nullptr, "H3 第二轮 VertexAttribBuffer 必须创建成功");
                Check(bm->GetBufferHolders()->LiveShareCount() == baseline + 1u,
                      "H3 第二轮装配份额计数必须可重复（+1）");
                hgl::scene::GeometryDataLifecycleAccess::Destroy(again);
                Check(bm->GetBufferHolders()->LiveShareCount() == baseline,
                      "H3 第二轮销毁后必须回到基线（无漂移）");
            }
        }

        // ── H4：保活窗口必须覆盖「命令所有者/行表在飞」这一段 ──────────────
        // H1-H3 只证明几何自己取/还份额。真正会出事的是另一种交错：命令所有者
        // （或行表）在飞期间持有一份份额，此时几何被销毁 —— 几何归还自己那份后
        // 缓冲仍有在世份额，因此**不得**被判为可退休，否则在飞读取会指向已销毁载荷。
        {
            GeometryData *in_flight = CreateGeometryData(bm, format, kVertexCount);
            if (Check(in_flight != nullptr, "H4 几何必须装配成功"))
            {
                VertexAttribBuffer *vab = in_flight->InitVertexAttribBuffer(0, nullptr, AnsiString("GeoHoldsInFlight"));
                if (Check(vab != nullptr, "H4 VertexAttribBuffer 必须创建成功"))
                {
                    const BufferHandle vab_handle = vab->GetHandle();
                    Check(vab_handle.IsValid(), "H4 装配后的 VertexAttribBuffer 必须已绑定托管句柄");
                    Check(bm->HasLiveBufferShares(vab_handle),
                          "H4 几何在册保活必须在托管侧可见（关闭期据此判定未收敛）");

                    ResourceHolderShare<BufferTag> in_flight_share;
                    if (Check(bm->AcquireBufferShare(vab_handle, in_flight_share),
                              "H4 在飞使用者必须能取得份额"))
                    {
                        hgl::scene::GeometryDataLifecycleAccess::Destroy(in_flight);
                        in_flight = nullptr;

                        Check(bm->HasLiveBufferShares(vab_handle),
                              "H4 几何已销毁但在飞份额未还 ⇒ 必须仍判为不可退休");

                        Check(in_flight_share.Release() != HolderReleaseStatus::AlreadyReleased,
                              "H4 在飞份额必须可正常归还");
                        Check(!bm->HasLiveBufferShares(vab_handle),
                              "H4 在飞份额归还后必须不再有在世份额");
                    }
                }

                if (in_flight)
                    hgl::scene::GeometryDataLifecycleAccess::Destroy(in_flight);
            }

            Check(bm->GetBufferHolders()->LiveShareCount() == baseline,
                  "H4 全部归还后份额计数必须回到基线");
        }

        Check(close_terminal(), "上下文必须关闭到终态");
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGeometryHoldsGPU"));

    Probe p;
    if (!p.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过几何保活真机验收");
        p.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    RunGeometryHolds(p);

    p.Teardown();

    Check(p.validation_errors == 0u, "全程不得出现 Vulkan validation 错误");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestGeometryHoldsGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestGeometryHoldsGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
