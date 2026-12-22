#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/systems/render/streaming/ModelStreamingSystem.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include<hgl/ecs/core/system/System.h>
#include<hgl/scene/vulkan/assets/ModelAsset.h>
#include<hgl/scene/vulkan/assets/GeometryAsset.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include "LifecycleTestAccess.h"
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/String.h>
#include <hgl/asset/AssetReadService.h>
#include <hgl/asset/LoadedFileManager.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/utf.h>
#include <hgl/time/Time.h>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

/**
 * 判据：`ModelStreamingSystem` 的守卫与外部设定。
 *
 * 本文件刻意**不碰设备**：流送系统的危险边界在「设备/上下文尚未就绪」那一侧
 * —— 那里最容易写出「拿空指针去查状态」的崩溃，而它离出事点很远。
 * 真机路径（读盘 → 解析 → 建 buffer）由阶段六的示例回归覆盖。
 *
 * 判据 5~8 同样不碰设备，但覆盖的是另一侧的危险边界：**收敛**。
 * 子项计数只要有一项既不落定也不失败，场景就永久停在 `Assembling` ——
 * 那不会崩溃、不会报错，只是永远画不出来，比崩溃更难查。
 */

static int g_fail = 0;

#define EXPECT(cond)                                                            \
    do                                                                          \
    {                                                                           \
        if (!(cond))                                                            \
        {                                                                       \
            GLogError(u8"判据失败：%s（%s:%d）", #cond, __FILE__, __LINE__);    \
            ++g_fail;                                                           \
        }                                                                       \
    } while (0)

namespace hgl::ecs
{
    struct ModelStreamingSystemTestAccess
    {
        static void SetReadService(ModelStreamingSystem &system,
                                   asset::AssetReadService *service)
        {
            system.read_service = service;
        }

        static void AcquireOneFrame(ModelStreamingSystem &system)
        {
            system.AcquireOneFrame();
        }
    };
}

namespace
{
    using namespace hgl;
    using hgl::scene::ModelAssetRegistryTestAccess;
    using namespace hgl::ecs;
    using hgl::asset::AssetReadService;
    using hgl::asset::AssetTaskSnapshot;
    using hgl::asset::AssetTaskState;

    bool WriteTempModel(const OSString &path, const char *bytes, const uint32 size)
    {
        io::FileOutputStream *stream = io::CreateFileOutputStream(path);
        if (!stream)
            return false;
        const bool ok = stream->Write(bytes, size) == static_cast<int64>(size);
        delete stream;
        return ok;
    }

    AnsiString PathUri(const OSString &path)
    {
        const U8String utf8 = ToU8String(path);
        return AnsiString(reinterpret_cast<const char *>(utf8.c_str()), utf8.Length());
    }

    void WaitReadServiceIdle(AssetReadService &service)
    {
        const double start = GetTimeSec();
        while (GetTimeSec() - start < 5.0)
        {
            service.Pump();
            service.Collect();
            if (service.GetJobCount() == 0)
                return;
            SleepSecond(0.002);
        }
    }

    void RunTwoWorldReadScenario(const OSString &file_path,
                                 const bool cancel_first_before_completion,
                                 const bool cancel_both_before_completion)
    {
        const char payload[] = "not-a-valid-model-pack-but-observable-bytes";
        const uint32 payload_size = static_cast<uint32>(sizeof(payload) - 1);
        filesystem::FileDelete(file_path);
        EXPECT(WriteTempModel(file_path, payload, payload_size));

        LoadedFileManager manager;
        EXPECT(manager.Start(1));
        {
            AssetReadService service(&manager);
            scene::ModelAssetRegistry registry;
            scene::SetDefaultModelAssetRegistry(&registry);
            scene::ModelAsset *asset = scene::RequestModelAsset(PathUri(file_path));
            EXPECT(asset != nullptr);

            ECSContext world_a("ReadWorldA");
            ECSContext world_b("ReadWorldB");
            ModelStreamingSystem system_a;
            ModelStreamingSystem system_b;
            scene::GeometryVertexFormat format;
            ::hgl::mtl::MaterialRecipe recipe;
            system_a.SetBuildSettings(format, &recipe, nullptr, 0, OS_TEXT("."));
            system_b.SetBuildSettings(format, &recipe, nullptr, 0, OS_TEXT("."));
            system_a.SetContext(&world_a);
            system_b.SetContext(&world_b);
            ModelStreamingSystemTestAccess::SetReadService(system_a, &service);
            ModelStreamingSystemTestAccess::SetReadService(system_b, &service);

            ModelStreamingSystemTestAccess::AcquireOneFrame(system_a);
            ModelStreamingSystemTestAccess::AcquireOneFrame(system_b);
            EXPECT(service.GetBroker().GetTaskCount() == 1);
            EXPECT(service.GetBroker().GetSubscriptionCount() == 2);
            EXPECT(service.GetJobCount() == 0);

            EXPECT(service.DispatchPending() == 1);
            EXPECT(service.GetStats().submitted_reads == 1);
            EXPECT(service.GetJobCount() == 1);

            if (cancel_both_before_completion)
            {
                system_a.Shutdown();
                system_b.Shutdown();
                EXPECT(service.GetBroker().GetTaskCount() == 0);
                EXPECT(service.GetBroker().GetSubscriptionCount() == 0);
                WaitReadServiceIdle(service);
                EXPECT(service.GetJobCount() == 0);
                EXPECT(service.GetStats().cancelled_reads == 1
                    || service.GetStats().completed_reads == 1);
            }
            else if (cancel_first_before_completion)
            {
                system_a.Shutdown();
                EXPECT(service.GetBroker().GetTaskCount() == 1);
                EXPECT(service.GetBroker().GetSubscriptionCount() == 1);
                EXPECT(service.GetJobCount() == 1);
                WaitReadServiceIdle(service);
                EXPECT(service.GetStats().submitted_reads == 1);
                EXPECT(service.GetStats().completed_reads == 1);
                system_b.Shutdown();
                EXPECT(service.GetBroker().GetTaskCount() == 0);
            }
            else
            {
                WaitReadServiceIdle(service);
                EXPECT(service.GetStats().submitted_reads == 1);
                EXPECT(service.GetStats().completed_reads == 1);
                system_a.Shutdown();
                EXPECT(service.GetBroker().GetTaskCount() == 1);
                system_b.Shutdown();
                EXPECT(service.GetBroker().GetTaskCount() == 0);
            }

            scene::SetDefaultModelAssetRegistry(nullptr);
        }
        manager.Stop();
        filesystem::FileDelete(file_path);
    }

    void TestTwoProductionWorldsShareRead()
    {
        const OSString root = OS_TEXT("ModelStreamingTwoWorldTmp");
        filesystem::DeletePath(root);
        EXPECT(filesystem::MakePath(root));
        RunTwoWorldReadScenario(root + OS_TEXT("/shared.dat"), false, false);
        RunTwoWorldReadScenario(root + OS_TEXT("/cancel_one.dat"), true, false);
        RunTwoWorldReadScenario(root + OS_TEXT("/cancel_last.dat"), false, true);
        filesystem::DeletePath(root);
    }

    // ── 判据 1：构造即自洽，析构可重入 ────────────────────────────────────

    void TestConstruction()
    {
        ModelStreamingSystem system;

        EXPECT(system.GetName() == AnsiString("ModelStreamingSystem"));

        // 纹理/几何流送都排在这个相位：本系统必须与它们同相位或更早，
        // 否则本帧拿到的字节要等下一帧才可能变成可画的图元。
        EXPECT(static_cast<ExecutionPhase>(system.GetSchedule().order) == ExecutionPhase::RenderPreBeginFrame);

        EXPECT(!system.HasBuildSettings());
        EXPECT(system.GetStreamCount() == 0);

        // 显式 Shutdown 之后再析构（析构里还会再调一次）不得重复释放。
        system.Shutdown();
        system.Shutdown();

        EXPECT(system.GetStreamCount() == 0);
        EXPECT(!system.HasBuildSettings());
    }

    // ── 判据 2：外部设定可读写 ────────────────────────────────────────────

    void TestBuildSettings()
    {
        ModelStreamingSystem system;

        scene::GeometryVertexFormat gvf;
        ::hgl::mtl::MaterialRecipe  recipe;

        const ::hgl::mtl::MaterialRecipe *table[2] = { &recipe, nullptr };

        system.SetBuildSettings(gvf, &recipe, table, 2, OS_TEXT("res/Scene"));
        EXPECT(system.HasBuildSettings());

        // 只给默认配方、不给表：多材质场景会全部退回默认配方，
        // 但系统必须接受这种「能用就行」的配置而不是拒绝。
        system.SetBuildSettings(gvf, &recipe, nullptr, 0);
        EXPECT(system.HasBuildSettings());

        // Shutdown 必须把设定一并清掉：残留设定会让重启后的首帧
        // 用上一份顶点格式去解析，布局对不上就是花屏。
        system.Shutdown();
        EXPECT(!system.HasBuildSettings());
    }

    // ── 判据 3：没有图形上下文时 Update 不得动句柄 ────────────────────────

    void TestUpdateWithoutContext()
    {
        scene::ModelAssetRegistry registry;
        scene::SetDefaultModelAssetRegistry(&registry);

        scene::ModelAsset *asset = scene::RequestModelAsset("pack(res):Probe/NoContext.Scene.model");
        EXPECT(asset != nullptr);

        {
            ModelStreamingSystem system;

            // 没有 ECSContext、没有 GraphicsContext：拿不到 LoadedFileManager，
            // 此时**不能**给句柄判失败（设备还没建好而已，不是场景有问题）。
            for (int i = 0; i < 3; ++i)
                system.Update(1.0f / 60.0f);

            EXPECT(asset->GetState() == scene::ModelAssetState::Unloaded);
            EXPECT(asset->GetFailReason().IsEmpty());
            EXPECT(system.GetStreamCount() == 0);
        }

        EXPECT(asset->GetState() == scene::ModelAssetState::Unloaded);

        scene::SetDefaultModelAssetRegistry(nullptr);

        EXPECT(scene::GetDefaultModelAssetRegistry() == nullptr);
        EXPECT(registry.GetCount() == 1);
        EXPECT(registry.GetPendingCount() == 1);
    }

    // ── 判据 4：注册表被清空后系统不得持悬垂指针 ──────────────────────────

    void TestRegistryClearWhileStreaming()
    {
        scene::ModelAssetRegistry registry;
        scene::SetDefaultModelAssetRegistry(&registry);

        ModelStreamingSystem system;

        {
            scene::ModelAsset *asset = scene::RequestModelAsset("pack(res):Probe/Dropped.Scene.model");
            EXPECT(asset != nullptr);
        }

        // 没有上下文时不会建流送条目；本判据验证的是「句柄被外部销毁」之后
        // 系统手里的指针不会变野 —— 一次 Update 就该安静地什么也不做。
        system.Update(1.0f / 60.0f);

        ModelAssetRegistryTestAccess::Clear(registry);

        system.Update(1.0f / 60.0f);
        system.Update(1.0f / 60.0f);

        EXPECT(system.GetStreamCount() == 0);

        system.Shutdown();

        scene::SetDefaultModelAssetRegistry(nullptr);
    }

    // ── 判据 5~8：空几何占位不得让场景永久停在 Assembling ────────────────
    //
    // `LoadStaticMesh` 对读盘失败的图元塞的是**默认构造**的 `PrimitiveAsset`
    // （`out_assets.emplace_back()`）：既无内联几何，也无几何资产句柄。
    // `PrimitiveAsset` 是不可变配对 ⇒ 这种占位之后没有任何路径能就绪。
    // 它若既不计就绪也不计失败，`GetPendingChildCount()` 永远归不了零，
    // `CommitModel()` 永远返回 false，场景就永久卡在 `Assembling`。
    //
    // 这几条判据同样不碰设备：`GeometryAsset(nullptr,nullptr,nullptr)` 停在
    // `MetaOnly`（真异步在途），`FailAsyncLoad` 造终态失败，未发布的
    // `Geometry(name,nullptr)` 没有池资源，析构走 `NothingToRelease`。

    /// 复刻 `AdvanceOne` 阶段 C 的逐帧收敛循环；返回是否在限帧内离开「还在装」。
    bool PumpUntilSettled(scene::ModelAsset &asset, int max_frames,
                          scene::GeometryAssetRegistry *geometry_registry = nullptr)
    {
        for (int frame = 0; frame < max_frames; ++frame)
        {
            if (!asset.IsLoading())
                return true;    ///<Ready / Failed 都是终态

            int total = 0, ready = 0, failed = 0;
            ModelStreamingSystem::CountPrimitives(asset.GetContent(), total, ready, failed, geometry_registry);

            const int ready_delta  = ready  - asset.GetReadyChildCount();
            const int failed_delta = failed - asset.GetFailedChildCount();

            if (ready_delta > 0 || failed_delta > 0)
            {
                if (asset.SettleAllChildren(ready_delta  > 0 ? ready_delta  : 0,
                                            failed_delta > 0 ? failed_delta : 0))
                {
                    asset.CommitModel();
                    return true;
                }
            }
        }

        return false;
    }

    /// 造一个已进入 `Assembling`、子任务数按 plan 估算的句柄（与阶段 B-1 一致）。
    scene::ModelAsset *BeginAssembling(const char *uri, int planned_children)
    {
        scene::ModelAsset *asset = scene::RequestModelAsset(AnsiString(uri));
        if (!asset || !asset->BeginStreaming(1))
            return nullptr;

        scene::ModelLoadPlan plan;
        scene::ModelLoadTask task;
        task.kind      = scene::AssetDepKind::Geometry;
        task.ref_count = 1;

        for (int i = 0; i < planned_children; ++i)
            plan.tasks.Add(task);

        asset->SetPlan(plan);
        return asset;
    }

    void TestPrimitiveTerminalCensus()
    {
        // rh4-pc-4e：终态检测经几何代际身份借用，故在途/失败资产必须**入表**携带
        // 有效句柄（栈资产无注册表上下文，借用拿不到载荷状态会被误判终态）。
        scene::GeometryAssetRegistry geo;
        geo.OpenGeometryUnloadGate();

        scene::GeometryAsset *pending = new scene::GeometryAsset(&geo, nullptr, nullptr); ///<MetaOnly：真异步在途
        scene::GeometryAsset *broken  = new scene::GeometryAsset(&geo, nullptr, nullptr);
        EXPECT(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(geo,pending));
        EXPECT(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(geo,broken));
        broken->FailAsyncLoad("Probe: geometry read failed");

        scene::Geometry           *inline_geo = scene::GeometryFactory::Create(AnsiString("Probe/Inline"), nullptr);
        ::hgl::mtl::MaterialRecipe recipe;

        scene::ModelAssetContent content;
        content.assets.emplace_back();                                  ///<空占位 ⇒ 终态
        content.assets.emplace_back(nullptr, pending, nullptr, 0);      ///<在途 ⇒ 继续等
        content.assets.emplace_back(nullptr, broken,  nullptr, 0);      ///<LoadFailed ⇒ 终态
        content.assets.emplace_back(inline_geo, &recipe);               ///<内联几何 ⇒ 就绪

        int total = 0, ready = 0, failed = 0;
        ModelStreamingSystem::CountPrimitives(content, total, ready, failed, &geo);

        EXPECT(total  == 4);
        EXPECT(ready  == 1);
        EXPECT(failed == 2);

        // 只剩真异步那一项值得再等一帧：其余三项都必须已落定。
        EXPECT(total - ready - failed == 1);
    }

    void TestEmptyGeometryPlaceholderConverges()
    {
        scene::ModelAssetRegistry registry;
        scene::SetDefaultModelAssetRegistry(&registry);

        scene::ModelAsset *asset =
            BeginAssembling("pack(res):Probe/EmptyGeometry.Scene.model", 2);
        EXPECT(asset != nullptr);

        if (asset)
        {
            EXPECT(asset->GetState() == scene::ModelAssetState::Assembling);

            scene::ModelAssetContent &content = asset->GetMutableContent();
            content.assets.emplace_back();
            content.assets.emplace_back();

            int total = 0, ready = 0, failed = 0;
            ModelStreamingSystem::CountPrimitives(content, total, ready, failed);
            asset->SetChildTotal(total);    ///<与阶段 B-2 一样换成真实图元口径

            EXPECT(asset->GetChildCount() == 2);

            // 缺陷复现点：修复前 failed 恒为 0，这里永远落不定。
            EXPECT(PumpUntilSettled(*asset, 8));
            EXPECT(asset->GetState() == scene::ModelAssetState::Ready);
            EXPECT(asset->GetPendingChildCount() == 0);
            EXPECT(asset->GetFailedChildCount()  == 2);

            // 降级语义不变：子项失败只告警，不把整场景判死。
            EXPECT(asset->GetFailReason().IsEmpty());
        }

        scene::SetDefaultModelAssetRegistry(nullptr);
        ModelAssetRegistryTestAccess::Clear(registry);
    }

    void TestAsyncGeometryKeepsWaiting()
    {
        scene::ModelAssetRegistry registry;
        scene::SetDefaultModelAssetRegistry(&registry);

        // rh4-pc-4e：在途资产入表携带有效句柄，settle 循环经注册表借用读载荷状态。
        scene::GeometryAssetRegistry geo;
        geo.OpenGeometryUnloadGate();
        scene::GeometryAsset *pending = new scene::GeometryAsset(&geo, nullptr, nullptr);
        EXPECT(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(geo,pending));

        scene::ModelAsset *asset =
            BeginAssembling("pack(res):Probe/AsyncGeometry.Scene.model", 2);
        EXPECT(asset != nullptr);

        if (asset)
        {
            scene::ModelAssetContent &content = asset->GetMutableContent();
            content.assets.emplace_back();                                ///<终态占位
            content.assets.emplace_back(nullptr, pending, nullptr, 0);    ///<真异步在途

            int total = 0, ready = 0, failed = 0;
            ModelStreamingSystem::CountPrimitives(content, total, ready, failed, &geo);
            asset->SetChildTotal(total);

            // 只有占位能落定；在途那一项**不得**被误判成失败。
            EXPECT(!PumpUntilSettled(*asset, 4, &geo));
            EXPECT(asset->GetState() == scene::ModelAssetState::Assembling);
            EXPECT(asset->GetFailedChildCount()  == 1);
            EXPECT(asset->GetPendingChildCount() == 1);

            // 几何流送落定失败 ⇒ 下一帧必须收敛，而不是继续无限等。
            pending->FailAsyncLoad("Probe: async geometry failed");

            EXPECT(PumpUntilSettled(*asset, 4, &geo));
            EXPECT(asset->GetState() == scene::ModelAssetState::Ready);
            EXPECT(asset->GetPendingChildCount() == 0);
            EXPECT(asset->GetFailedChildCount()  == 2);
        }

        scene::SetDefaultModelAssetRegistry(nullptr);
        ModelAssetRegistryTestAccess::Clear(registry);
    }

    void TestMixedReadyAndFailedConverges()
    {
        scene::ModelAssetRegistry registry;
        scene::SetDefaultModelAssetRegistry(&registry);

        scene::Geometry           *inline_geo = scene::GeometryFactory::Create(AnsiString("Probe/Mixed"), nullptr);
        ::hgl::mtl::MaterialRecipe recipe;

        scene::ModelAsset *asset =
            BeginAssembling("pack(res):Probe/MixedGeometry.Scene.model", 2);
        EXPECT(asset != nullptr);

        if (asset)
        {
            scene::ModelAssetContent &content = asset->GetMutableContent();
            content.assets.emplace_back(inline_geo, &recipe);    ///<就绪
            content.assets.emplace_back();                        ///<终态占位

            int total = 0, ready = 0, failed = 0;
            ModelStreamingSystem::CountPrimitives(content, total, ready, failed);
            asset->SetChildTotal(total);

            EXPECT(PumpUntilSettled(*asset, 8));
            EXPECT(asset->GetState() == scene::ModelAssetState::Ready);
            EXPECT(asset->GetReadyChildCount()   == 1);
            EXPECT(asset->GetFailedChildCount()  == 1);
            EXPECT(asset->GetPendingChildCount() == 0);
        }

        scene::SetDefaultModelAssetRegistry(nullptr);
        ModelAssetRegistryTestAccess::Clear(registry);
    }
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    logger::InitLogger(OS_TEXT("TestModelStreamingSystem"));

    TestConstruction();
    TestBuildSettings();
    TestUpdateWithoutContext();
    TestRegistryClearWhileStreaming();
    TestPrimitiveTerminalCensus();
    TestEmptyGeometryPlaceholderConverges();
    TestAsyncGeometryKeepsWaiting();
    TestMixedReadyAndFailedConverges();
    TestTwoProductionWorldsShareRead();

    if (g_fail > 0)
    {
        GLogError(u8"=== TestModelStreamingSystem: %d 项判据失败 ===", g_fail);
        return 1;
    }

    GLogInfo(u8"=== TestModelStreamingSystem: 全部测试通过 ===");
    return 0;
}
