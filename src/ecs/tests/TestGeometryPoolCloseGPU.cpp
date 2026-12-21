/**
 * rh11-geometry-pool-close：共享顶点池在「设备丢失」关闭路径上的寿命验收。
 *
 * 被验收的生产链：AppFramework::Close → 设备静默返回 DEVICE_LOST → 设备终态仲裁
 * → GraphicsContext 退休 → GeometryManager::Release → 共享池销毁 → 交还 IBO/VertexAttribBuffer。
 *
 * 背景缺陷（已证实，非推测）：
 *   `GeometryManager::Release()` 只在 `IsQuiesceProven()` 时放行，设备丢失路径没有
 *   任何调用点会兑现它。而 `GraphModuleManager` 析构先 `Release()` 再按创建顺序
 *   `delete` 模块 —— `BufferManager`（池的分配器）比 `GeometryManager` 更早创建，
 *   因此也更早被删除。于是池在析构时把借用与句柄交还给已亡的分配器。
 *
 * 断言：
 *   G1 设备丢失后首次关闭如实报告 `DeviceLostLeaked`（资源未收敛，零销毁）。
 *   G2 重试到达 `DeviceLostFinalized` 且宿主关闭结束。
 *   G3 全程不得出现「已推迟却仍被销毁」的几何管理器（该状态意味着寿命链已断）。
 *
 * 诚实边界：G3 是对「推迟状态从未被兑现」的确定性记账，不是对已发生 use-after-free
 * 的复现；未启用 ASan 时真实的悬垂访问不保证崩溃。
 */

#include <hgl/app/AppFramework.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/geo/GeometryBufferPool.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstdint>
using namespace hgl::app;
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

    void RunGeometryPoolClose()
    {
        AppFramework app(OS_TEXT("TestGeometryPoolCloseGPU"));

        const uint32_t deferred_baseline = GeometryManager::GetDeferredDestroyedCount();

        if (!app.Init(64, 64))
        {
            GLogWarning(u8"跳过共享顶点池关闭子用例：AppFramework::Init 失败");
            (void)app.Close();
            return;
        }

        Device *device = app.GetDevice();
        GraphicsContext *graphics =
            app.GetECSContext()->Environment().GetGraphicsContext();

        if (!Check(device && graphics && graphics->GetGeometryManager(),
                   "设备丢失用例必须有活动的几何管理模块"))
        {
            (void)app.Close();
            return;
        }

        // 建一个真实共享池：它的析构会把 IBO 借用与 VertexAttribBuffer 句柄交还给 BufferManager。
        const GeometryVertexFormat format{ { VertexSemantic::Position, VF_V3F } };
        GeometryBufferPool *pool = graphics->GetGeometryManager()->CreateGeometryBufferPool(format);

        if (!Check(pool != nullptr && pool->Init(4096, 4096, IndexType::U32),
                   "共享顶点池必须创建并初始化成功"))
        {
            (void)app.Close();
            return;
        }

        DeviceClosePolicy policy;
        policy.use_index_timeout_ns = 10000000ull;

        // G1：静默期间设备丢失 ⇒ 资源未收敛，必须如实保留（零销毁）。
        SubmissionFaults::Arm(kSubmissionFaultQuiesceDeviceLost, 1u);
        const DeviceCloseReport first = app.Close(policy);
        SubmissionFaults::Clear();

        if (!Check(first.status == DeviceCloseStatus::DeviceLostLeaked,
                   "G1 设备丢失且资源未收敛时必须报告 DeviceLostLeaked"))
            GLogError(u8"  首轮实况：%s", first.ToString().c_str());

        Check(!app.IsClosed(), "G1b 首轮不得谎称宿主已关闭");

        // G2：重试走设备终态仲裁。
        const DeviceCloseReport second = app.Close(policy);
        if (!Check(second.status == DeviceCloseStatus::DeviceLostFinalized,
                   "G2 重试必须到达设备丢失终态"))
            GLogError(u8"  重试实况：%s", second.ToString().c_str());

        Check(app.IsClosed(), "G2b 设备丢失终态必须结束宿主关闭");

        // G3：推迟状态必须被兑现，不得留到管理器析构。
        Check(GeometryManager::GetDeferredDestroyedCount() == deferred_baseline,
              "G3 关闭流程必须在模块销毁前兑现几何池的推迟释放");
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGeometryPoolCloseGPU"));

    RunGeometryPoolClose();

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestGeometryPoolCloseGPU: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestGeometryPoolCloseGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
