/**
 * c06-bare-render-path：裸 `world->Render`（交换链主帧）驱动后关闭收敛真机验收。
 *
 * 背景：`RunFramework` / 离屏 `RenderTo` 路径关闭都能收敛，但「裸主帧」——
 * 只用 `ECSContext::Render(dt, pre_render)` 连续出帧、不走取图/呈现配对——
 * 关闭时会报 `buffer lifecycle not converged: pending=N`。本用例就是这条路径的
 * 回归门：**在这里红了，说明某个所有者没有在自己的关闭路径收敛用途集**。
 *
 * 用例只做三件事，不做任何兜底：
 *   BR-1 主帧驱动 N 帧后，宿主关闭必须达终态成功；
 *   BR-2 `AppFramework::IsClosed()` 必须为真；
 *   BR-3 关闭报告里的帧事务引用/待丢弃必须归零（没有绕过托管登记的残留）。
 *
 * 注：不能在 `Close()` **之后**读 `device->GetTrackedObjectCount()`——宿主关闭成功
 * 就已经销毁了设备，那是悬垂读取（会把随机内存当成对象数）。设备侧的对象回收早已
 * 由 `DeviceCloseReport` 的环/域/记录/租约四项残留承载，此处直接用它。
 *
 * 失败时打印的是 `BufferManager::DescribePendingLifecycleBlockers` + 
 * `ResourceUseIndex::DescribeHolders` 的原始归因（label / state / present /
 * live / rec / resub / acc / frozen / unproven），据此定位持有者，不在关闭门口猜。
 */

#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <functional>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::ecs;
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

    /// 裸主帧推进一帧：只走 `Render`，不做取图/提交/呈现配对。
    void BareFrame(ECSContext *world)
    {
        world->Tick(0.016f);
        world->Render(0.016f, std::function<void(float)>());
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBareRenderCloseGPU"));

    AppFramework app(OS_TEXT("TestBareRenderCloseGPU"));
    if (!app.Init(128, 128))
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过裸主帧关闭验收");
        (void)app.Close();
        return 77;
    }

    Device *device = app.GetDevice();
    ECSContext *world = app.GetECSContext();
    if (!Check(device != nullptr && world != nullptr, "BR-0 初始化后设备与世界必须存在"))
    {
        (void)app.Close();
        return 1;
    }

    constexpr int kBareFrames = 5;

    for (int i = 0; i < kBareFrames; ++i)
        BareFrame(world);

    const DeviceCloseReport report = app.Close();

    if (!report.IsTerminalSuccess())
    {
        GLogError(u8"BR-1 宿主关闭未达终态：stage=%d status=%d reason=%s",
                  static_cast<int>(report.stage),
                  static_cast<int>(report.status),
                  report.reason.c_str());
    }

    Check(report.IsTerminalSuccess(), "BR-1 裸主帧 N 帧后宿主关闭必须达终态成功");
    Check(app.IsClosed(), "BR-2 AppFramework::IsClosed() 必须为真");

    if (report.resource_refs != 0 || report.resource_discards != 0)
        GLogError(u8"BR-3 关闭报告仍有事务残留：resource_refs=%lld resource_discards=%lld",
                  static_cast<long long>(report.resource_refs),
                  static_cast<long long>(report.resource_discards));

    Check(report.resource_refs == 0 && report.resource_discards == 0,
          "BR-3 关闭报告中的帧事务引用与待丢弃必须归零");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestBareRenderCloseGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestBareRenderCloseGPU: %d/%d 项失败 ===", g_failed, g_checks);
    return 1;
}
