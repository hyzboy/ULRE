/**
 * p5-test-text-buffers：文本渲染缓冲（SSBO 三表）在真实设备下的覆盖、在飞扩容、
 * 旧版本保活、逐帧写入同步与关闭收敛验收。
 *
 * 与纯 CPU 的 `TestTextTeardown`（源码契约 + 空管线幂等）互补：
 *   TB-1 首帧建立：TextComponent 驱动 TextRenderPipeline 首帧分配三表 SSBO。
 *   TB-2 在飞扩容与旧表保活：大幅扩长文本发布完整新代际，设备未静默前
 *        旧 Generation Range 留在 RangePool 退休队列保活，Block 不因每代更新而重建。
 *   TB-3 同容量更新也必须发布完整新代际（三表+参数行），不得原地覆盖旧代际。
 *   TB-4 关闭门控与终态收敛：设备仍开放准入时单独 Close 世界必须 Blocked（不半拆）；
 *        宿主 AppFramework::Close() 证明静默后，所有当前三表与 retired_ssbo
 *        全部释放，达终态成功。
 */

#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/components/TextComponent.h>
#include <hgl/type/Smart.h>
#include <hgl/ecs/support/text/TextRenderPipeline.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/font/FontSource.h>
#include <hgl/scene/font/TextCharSSBO.h>
#include <hgl/world/assembly/OffscreenWorld.h>
#include <hgl/math/Projection.h>
#include <hgl/color/Color4ub.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::world;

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

    U16String MakeLongText()
    {
        U16String out;
        // 构造超过 128 个不同字符的多行文本，必然触发 CharInfo 与 CharInstance 扩容。
        out.Strcat(OS_TEXT("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!@#$%^&*()-_=+[]{}|;:,.<>?/~`"));
        out.Strcat(OS_TEXT("\n第2行：测试文本在飞扩容与旧表保活、逐帧写入与关闭收敛。\n"));
        out.Strcat(OS_TEXT("第3行：确保不同字符数与实例数同时超过首帧容量，触发 RebuildTextSSBO。"));
        return out;
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextBufferCoverageGPU"));

    AppFramework app(OS_TEXT("TestTextBufferCoverageGPU"));
    if (!app.Init(128, 128))
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过文本缓冲真机验收");
        (void)app.Close();
        return 77;
    }

    Device *device = app.GetDevice();
    GraphicsContext *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
    OffscreenWorldDesc desc;
    desc.width = 128;
    desc.height = 128;
    desc.name = "TextBufferProbe";
    desc.resource_prefix = "TextBufferProbe";
    desc.has_depth = true;
    desc.clear_color = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    if (!Check(device != nullptr && world != nullptr && target != nullptr, "TB-0 初始化后设备与离屏世界必须存在"))
    {
        if (host)
            host.Discard();
        (void)app.Close();
        return 1;
    }

    EnsureCoreEcsSystems(world, target);
    Entity *camera_entity = world->CreateEntity<Entity>("TextProbeCamera");
    CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
    if (!Check(camera != nullptr, "TB-0 必须能创建相机"))
    {
        AnsiString reason;
        if (host && !host->DestroyDependents(reason))
            host.Discard();
        (void)app.Close();
        return 1;
    }
    camera->control_mode = CameraControlMode::Free;
    camera->custom_matrices = true;
    camera->position = math::Vector3f(0.0f, 0.0f, 10.0f);
    camera->forward = math::Vector3f(0.0f, 0.0f, -1.0f);
    camera->right = math::Vector3f(-1.0f, 0.0f, 0.0f);
    camera->world_up = math::Vector3f(0.0f, 1.0f, 0.0f);
    camera->custom_view = math::LookAtMatrix(camera->position,
                                              math::Vector3f(0.0f, 0.0f, 0.0f),
                                              camera->world_up);
    camera->custom_projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
    camera->is_main_camera = true;
    camera->viewport_info = target->GetViewportInfo();
    camera->matrix_dirty = true;

    TargetPassRequest req{};
    req.target = target;
    req.camera = camera;
    req.delta_time = 0.016f;
    req.use_target_clear = false;
    req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
    auto RenderFrame = [&]() -> bool
    {
        return Check(world->RenderTo(req), "文本测试 RenderTo 失败");
    };

    FontSourceLease fs = CreateFontSource(OS_TEXT("微软雅黑"), 24);
    if (!fs)
    {
        GLogWarning(u8"系统缺少测试字体「微软雅黑」，跳过文本缓冲真机验收");
        AnsiString reason;
        if (host && !host->DestroyDependents(reason))
            host.Discard();
        (void)app.Close();
        return 77;
    }

    const size_t tracked_before_text = device->GetTrackedObjectCount();

    Entity *entity = world->CreateEntity();
    TextComponent *tc = entity ? entity->AddComponent<TextComponent>() : nullptr;
    if (!Check(tc != nullptr, "TB-1 必须能创建 TextComponent"))
    {
        (void)app.Close();
        return 1;
    }

    layout::CharStyle cs{};
    cs.text_color = HGL_U8_TO_RGBA8(255, 255, 255, 255);
    tc->SetFontSource(fs);
    tc->SetStartPosition({ 10, 10 });
    tc->SetCharStyle(cs);
    // 初始 140 字符但只有 2 个唯一字符：图集容量足以覆盖后续 135 个唯一字符；
    // 后续长文本 (164 字符/135 唯一) 会同时触发 CharInfo 与 CharInstance 扩容。
    U16String initial_text;
    for (int i = 0; i < 70; ++i)
        initial_text.Strcat(OS_TEXT("Hi"));
    tc->SetText(initial_text);

    // TB-1：首帧建立三表 SSBO
    RenderFrame();
    const size_t tracked_after_first = device->GetTrackedObjectCount();
    Check(tracked_after_first >= tracked_before_text,
          "TB-1 首帧后设备跟踪对象数不得低于基线");

    auto *text_pipeline = dynamic_cast<TextRenderPipeline *>(
        world->PipelineRegistry().Get("Text"));
    Check(text_pipeline != nullptr, "TB-1 必须能取得 TextRenderPipeline");
    TextRenderPipeline::TextResourceStats before{};
    const bool have_before = text_pipeline
        && text_pipeline->GetResourceStats(fs.Handle(), ::hgl::mtl::RenderLayer::UI2D, before);
    GLogInfo(u8"[TB] before have=%d chars=%u cap=(%u,%u,%u) retired=%u pipe=%p",
             have_before ? 1 : 0, before.draw_char_count,
             before.char_info_capacity, before.char_style_capacity, before.char_instance_capacity,
             before.retired_ssbo_count, (void*)text_pipeline);
    Check(have_before && before.draw_char_count == 140u
          && before.char_info_capacity > 0u && before.char_instance_capacity > 0u,
          "TB-1 首帧必须发布 140 字符并建立三表");

    // TB-1b：在同一个事务里令 CharInstance 候选失败（此前 CharInfo 候选已准备）。
    // 必须整体回滚：旧绘制数量、旧容量、旧缓冲保持，且组件脏位保留供下帧自动重试。
    if (text_pipeline)
        text_pipeline->FailNextTextSSBORebuildForTesting(2);
    tc->SetText(MakeLongText());
    RenderFrame();
    TextRenderPipeline::TextResourceStats failed{};
    const bool have_failed = text_pipeline
        && text_pipeline->GetResourceStats(fs.Handle(), ::hgl::mtl::RenderLayer::UI2D, failed);
    GLogInfo(u8"[TB] failed have=%d chars=%u cap=(%u,%u,%u) retired=%u",
             have_failed ? 1 : 0, failed.draw_char_count,
             failed.char_info_capacity, failed.char_style_capacity, failed.char_instance_capacity,
             failed.retired_ssbo_count);
    Check(have_failed && failed.draw_char_count == before.draw_char_count
          && failed.char_info_capacity == before.char_info_capacity
          && failed.char_style_capacity == before.char_style_capacity
          && failed.char_instance_capacity == before.char_instance_capacity
          && failed.retired_ssbo_count == before.retired_ssbo_count
          && failed.published_generation == before.published_generation,
          "TB-1b 任一表准备失败不得发布混合版本，旧代际、容量与绘制数量必须保持不变");
    Check(device->GetTrackedObjectCount() >= tracked_after_first,
          "TB-1b 失败事务必须回滚候选且保留旧资源");

    // 下一次 Tick 必须自动重试成功并发布新增容量，证明失败事务没有清掉待消费脏位。
    RenderFrame();
    TextRenderPipeline::TextResourceStats retried{};
    const bool have_retried = text_pipeline
        && text_pipeline->GetResourceStats(fs.Handle(), ::hgl::mtl::RenderLayer::UI2D, retried);
    GLogInfo(u8"[TB] retried have=%d chars=%u cap=(%u,%u,%u) retired=%u",
             have_retried ? 1 : 0, retried.draw_char_count,
             retried.char_info_capacity, retried.char_style_capacity, retried.char_instance_capacity,
             retried.retired_ssbo_count);
    Check(have_retried && retried.draw_char_count > before.draw_char_count,
          "TB-1b 失败事务后下帧必须自动重试并发布新文本版本");
    Check(have_retried && retried.char_info_capacity > before.char_info_capacity
          && retried.char_instance_capacity > before.char_instance_capacity,
          "TB-1b 重试成功后 CharInfo/CharInstance 必须扩容到新容量");
    Check(have_retried && retried.retired_ssbo_count >= 1u
          && retried.published_generation == before.published_generation + 1u,
          "TB-1b 成功切换后四表打包的旧 Generation Range 必须整体挂入身份退休队列");
    Check(have_retried && retried.range_block_count == 1u
          && retried.range_block_creations == 1u
          && retried.range_allocation_failures == 0u,
          "TB-1b 新代际必须复用同一个大 Block，不得为每代新建 VkBuffer");

    // TB-2：在飞扩容 + 旧表保活（未静默前不得原地删除旧 SSBO）
    tc->SetText(MakeLongText() + U16String(OS_TEXT(" additional expansion payload 0123456789 qrstuvwxyz")));
    RenderFrame();
    const size_t tracked_after_grow = device->GetTrackedObjectCount();
    Check(!device->IsQuiesceProven(),
          "TB-2 扩容后设备尚未进入静默阶段");
    Check(tracked_after_grow >= tracked_after_first,
          "TB-2 设备未静默前旧 SSBO 必须保活（TrackedObjectCount 不得下降）");
    TextRenderPipeline::TextResourceStats grown{};
    const bool have_grown = text_pipeline
        && text_pipeline->GetResourceStats(fs.Handle(), ::hgl::mtl::RenderLayer::UI2D, grown);
    Check(have_grown && grown.draw_char_count > retried.draw_char_count,
          "TB-2 再次增长必须发布更多字符并扩容");
    Check(have_grown && grown.published_generation > retried.published_generation,
          "TB-2 扩容发布必须产生新的文本代际");

    // TB-3：数量不增长的更新同样必须发布完整新代际，禁止原地覆盖旧代际的三表/参数行。
    tc->SetText(U16String(OS_TEXT("Frame3-SyncWrite-Check")));
    RenderFrame();
    Check(device->GetTrackedObjectCount() >= tracked_after_first,
          "TB-3 逐帧写入后资源仍处于有效托管状态");
    TextRenderPipeline::TextResourceStats same_capacity{};
    const bool have_same = text_pipeline
        && text_pipeline->GetResourceStats(fs.Handle(), ::hgl::mtl::RenderLayer::UI2D, same_capacity);
    Check(have_same && same_capacity.draw_char_count == 22u
          && same_capacity.char_info_capacity >= 1u
          && same_capacity.char_instance_capacity >= same_capacity.draw_char_count
          && same_capacity.published_generation == grown.published_generation + 1u
          && same_capacity.retired_ssbo_count >= 1u
          && same_capacity.range_block_count == 1u,
          "TB-3 同容量更新必须发布完整新代际，旧 Generation Range 挂入身份退休队列且不新增 Block");

    // TB-4a：设备仍开放准入时单独 Close 世界必须 Blocked（不得半拆）
    const DeviceCloseReport blocked = world->Close();
    Check(blocked.status == DeviceCloseStatus::Blocked,
          "TB-4a 设备未静默时独立关闭世界必须 Blocked");
    Check(!world->IsClosed(),
          "TB-4a Blocked 后世界不得标记为已关闭");

    // TB-4b：宿主走完 StopAdmissions → Quiesce → 释放 retired_ssbo 与当前三表 → 终态成功
    const auto prepared = app.PrepareClose();
    Check(prepared.status == DeviceCloseStatus::GatePrepared, "TB-4b PrepareClose 未通过");
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError(u8"[TB] DestroyDependents 失败：%s", reason.c_str());
            host.Discard();
            Check(false, "TB-4b 离屏世界关闭依赖销毁失败");
        }
    }
    // FontSourceLease 必须在世界/设备关闭前交还，避免注册表关闭时仍有有效借用。
    fs = FontSourceLease();
    const DeviceCloseReport final_report = app.Close();
    Check(final_report.IsTerminalSuccess(),
          "TB-4b 宿主关闭必须达终态成功（retired_ssbo 与三表全部收敛）");
    Check(app.IsClosed(),
          "TB-4b AppFramework::IsClosed() 必须为真");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestTextBufferCoverageGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestTextBufferCoverageGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
