// 资源遥测生产注销点逐项验收（交接评审④）：PL1–PL7 纯 CPU，PL8 需真实设备
#include <hgl/scene/geo/GeometryFactory.h>
//（缺设备自行 [SKIP]，不折算成通过）
//
// 评审④指出：行为测试只覆盖了 ModelAssetRegistry，其余新增注销点的真实销毁、
// 跨上下文与地址复用尚未逐项验证。本测试把每个生产发布者都走一遍
// 「登记 → 发布 → 销毁 → 注销 → 再刷新安全」：
//
//   PL1  TextureAssetTable       表侧工厂登记即发布；析构注销；帧边界不再重读旧表
//   PL2  MaterialRecipeRegistry  配方登记连带纹理表发布（2 行）；反复创建/销毁
//                                超过发布者表容量（64）不得产生拒绝
//   PL3  GeometryAssetRegistry   两阶段登记即发布；析构注销
//   PL4  PrimitiveAssetRegistry  装配失败不得泄漏发布者（运行时）+ 注销/发布点
//                                顺序（源码契约；几何创建设备绑定，CPU 无法装配）
//   PL5  跨上下文                同类两表销毁其一不影响另一行；跨类销毁互不影响
//   PL6  地址复用                同一池槽重建，旧行不得复活，
//                                新发布必须按新行登记
//   PL7  源码契约                GlobalSSBOBufferRegistry / RenderPass 注销点的
//                                文本顺序（注销先于槽表失效、先于 Vk 对象销毁）
//   PL8  真机有界探针            在真实 VkDevice 上把 SSBO/RenderPass 发布者跑一遍
//                                「创建 → 使用 → 销毁 → 关闭」，§2b 再走完整材质链
//                                建出存活管线验证 pipeline_slots 账本发布；用上下文
//                                与设备的正式 Close 协议给关闭顺序的运行证据
//
// ModelAssetRegistry 已由 TestModelAssetOwnership 的 RL 用例覆盖（100 轮创建/销毁），
// 此处不重复。
//
// 限制记录（PL8 补上运行证据后仍然成立的边界）：
//   · PL7 的源码契约不被 PL8 取代 —— 文本顺序是「注销点写在成员销毁之前」这一实现的
//     守卫，PL8 证的是这条实现在真机上跑通且未留下悬空发布者；两者互补，缺一口径就漏。
//   · PrimitiveAssetRegistry 的成功装配链由 §2c 在真机覆盖（builtin 几何建 GPU
//     缓冲 + 配方解析 → GetOrCreate 登记「图元→几何」依赖边并发布账本 → Clear
//     摘边/失效 → 析构注销先于槽表销毁）。仍不跑帧循环、不等在飞完成信号，故
//     图元的在飞 GPU 退休不在本探针声称范围（PL4 另覆盖失败路径与源码契约）。
//   · RenderPass 只有管线（`pipeline_slots`）才在生产里发布。PL8 §2 覆盖「通道
//     建/销 + 析构终态发布与注销」；§2b（开发形态）走完整材质链（领域后端 + GLSL
//     现编 + pass-profile 选择 → AcquireShaderProgram → CreatePipeline）在真机上
//     建出存活管线，验证 pipeline_slots 身份/账本发布/跨通道隔离/释放收割。
//     发行形态（ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）无编译器，§2b 不编入，管线
//     发布退回 PL7 源码契约。在飞 GPU 退休由 GPU 专项测试负责，此处不声称。
//   · 无设备 / 无驱动（窗口/实例/设备任一环建不起来）⇒ 记 [SKIP] 并按验收口径
//     **不算通过**；设备一旦就位，其后任何失败一律判红，不再折算成跳过。
//   · 本探针要求「预设采样器注册晚于 `module_manager->SetGraphicsContext(this)`」：
//     在此之前 SamplerManager 取不到设备，`CreateSampler` 必然失败并让
//     `GraphicsContext::Initialize()` 直接返回 false，整段真机验证无从谈起。
//   · 真机残留现为硬判据：设备正式 `Close()` 到终态后 `GetTrackedObjectCount()`
//     必须为 0（此前 4 个 SSBO 残留已由 rh-p2-1 关闭修复堵上）；验证层错误
//     由注入计数器计数，全程必须为 0。
//
// 运行要求：工作目录为仓库根（PL4 的 builtin 解析读 res/geo/presets/，
// PL7 读生产源码），ctest 注册已提供 WORKING_DIRECTORY。PL8 需要可用的
// Vulkan 设备与窗口系统；缺任一环自行跳过，与其余 GPU 测试同口径。

#include <hgl/scene/module/TextureAssetTable.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include "LifecycleTestAccess.h"
#include <hgl/scene/vulkan/assets/PrimitiveAssetSpec.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/module/RenderPassManager.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/scene/ssbo/SSBOTypes.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/PipelineConfig.h>
#include <hgl/ShaderCompilerAPI.h>
#include <hgl/render/vulkan/VKRenderPass.h>
#include <hgl/render/vulkan/VKRenderAttachmentInfo.h>
#include <hgl/scene/vulkan/assets/MaterialRecipeRegistry.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/platform/Window.h>
#include <hgl/type/FixedValuePool.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/ObjectUtil.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>

#include "TestVKValidationCount.h"

#include <cstring>  // strstr：PL7 源码契约

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
namespace hgl::mtl
{
    // 领域构建后端显式接线（定义在 ULRE.ShaderProgramBuild）。与 AppFramework 同款
    // 前向声明：探针自行安装/复原，不依赖框架生命周期钩子。
    void InstallDomainShaderBuildBackend();
    void UninstallDomainShaderBuildBackend();
}
#endif

using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_failed = 0;
    int g_passed = 0;
    int g_skipped = 0;

    // PL8 专用：环境拿不到设备/驱动时记跳过，绝不折算成通过；设备就位后失败一律判红。
    void Skip(const char *reason)
    {
        ++g_skipped;
        GLogInfo(u8"[SKIP] PL8 %s", reason);
    }

    bool Check(bool condition, const char *message)
    {
        if (condition)
        {
            ++g_passed;
            return true;
        }

        ++g_failed;
        GLogError(u8"[FAIL] %s", message);
        return false;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    /// 段内顺序契约：first 必须出现在 second 之前（两者都须在段内）。
    bool SegmentOrdered(const AnsiString &src, const char *begin_needle,
                        const char *end_needle, const char *first, const char *second)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        const char *a = strstr(segment.c_str(), first);
        const char *b = strstr(segment.c_str(), second);

        return a && b && a < b;
    }

    int CountOccurrences(const AnsiString &src, const char *needle)
    {
        const int   len = static_cast<int>(strlen(needle));
        const char *p   = src.c_str();
        int         n   = 0;

        while (p && (p = strstr(p, needle)) != nullptr)
        {
            ++n;
            p += len;
        }

        return n;
    }

    // 与 TestMaterialRecipeHandleLifecycle 的 R1 同一份最小合法配方（CPU 可登记）。
    constexpr char kOwnerRecipe[] =
        "schema = 1\n"
        "name = \"Owner.Base\"\n"
        "domain = \"UnlitTexture\"\n"
        "\n"
        "[render_state]\n"
        "alpha_cutoff = 0.5\n"
        "\n"
        "[[textures]]\n"
        "name = \"base_color\"\n"
        "asset = \"res/image/owner.Tex2D\"\n"
        "layer = 2\n";

    bool RegisterOwnerRecipe(::hgl::mtl::MaterialRecipeRegistry &registry, TextureManager &tm)
    {
        return registry.RegisterRecipeSource(OS_TEXT("pl-owner-test"),
                                             kOwnerRecipe,
                                             static_cast<int>(strlen(kOwnerRecipe)),
                                             &tm);
    }

    class TestGeometry : public Geometry
    {
    public:
        explicit TestGeometry(const char *name)
            : Geometry(AnsiString(name), nullptr) {}
    };

    /// 与生产 RegisterAsset 同一套两阶段登记（参照 TestGeometryAssetOwnership）。
    bool RegisterTestGeometry(GeometryAssetRegistry &registry, const char *name)
    {
        ManagedArray<GeometryAsset> assets;
        GeometryAsset *asset = assets.Create(&registry, nullptr, nullptr);

        // 几何必须经工厂构造：直接 new Geometry 由编译期权限挡住。
        TestGeometry *geo = static_cast<TestGeometry *>(
            GeometryFactory::Create(AnsiString(name), nullptr));

        const bool committed = asset->CommitGeometry(geo);

        // 失败载荷已由句柄处置；成功则由句柄持有，两者都不再由本函数持有。

        if (!committed)
        {
            GLogError(u8"测试几何提交失败");
            return false;
        }

        if (!hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(registry,asset))
        {
            GLogError(u8"测试几何登记失败");
            return false;
        }

        assets.DetachAt(0);
        return true;
    }

    struct RegistryStorage
    {
        alignas(GeometryAssetRegistry) unsigned char bytes[sizeof(GeometryAssetRegistry)];
    };

    class RegistrySlot
    {
        RegistryStorage *storage;
        GeometryAssetRegistry *registry = nullptr;

    public:
        explicit RegistrySlot(RegistryStorage *s) : storage(s) {}
        ~RegistrySlot() { Clear(); }

        GeometryAssetRegistry *Create()
        {
            if (registry)
                return nullptr;
            auto *target = reinterpret_cast<GeometryAssetRegistry *>(storage->bytes);
            hgl::construct_at(target);
            registry = target;
            return registry;
        }

        void Clear()
        {
            if (registry)
            {
                hgl::destroy_at(registry);
                registry = nullptr;
            }
        }
    };

    // ── PL1：TextureAssetTable ────────────────────────────────────────────
    void TestTextureTableLifetime()
    {
        auto &ledger = GetResourceTelemetryLedger();
        ledger.Reset();

        {
            TextureAssetTable table(nullptr);
            const TextureHandle handle =
                table.GetOrCreateRenderTarget(OS_TEXT("PL1Rt"), OS_TEXT("color"));

            if (!Check(handle.IsValid(), "PL1 前置：无设备也能登记 RenderTarget 句柄"))
                return;

            Check(1 == ledger.GetPublisherCount(), "PL1 登记后账本必须恰有一个发布者");

            ledger.RefreshAll();
            Check(1 == ledger.GetRefreshablePublisherCount(), "PL1 帧边界必须能重读该发布者");
        }

        Check(0 == ledger.GetPublisherCount(), "PL1 表析构后发布者必须注销");

        ledger.RefreshAll();   // 若残留悬垂行，这一步会按旧地址重读已释放内存
        Check(0 == ledger.GetRefreshablePublisherCount(), "PL1 析构后帧边界不得再重读旧表");
        Check(0 == ledger.GetPublishRejected(), "PL1 正常登记不得产生拒绝");
    }

    // ── PL2：MaterialRecipeRegistry（含发布者表耗尽回归）─────────────────
    void TestRecipeRegistryLifetime()
    {
        auto &ledger = GetResourceTelemetryLedger();
        ledger.Reset();

        {
            TextureManager tm(nullptr);
            ::hgl::mtl::MaterialRecipeRegistry registry;

            if (!Check(RegisterOwnerRecipe(registry, tm), "PL2 前置：配方注册必须成功"))
                return;

            // 配方登记连带在 TextureManager 的表里创建纹理资产 ⇒ 两行发布者。
            Check(2 == ledger.GetPublisherCount(), "PL2 配方与纹理表必须各登记一行发布者");

            ledger.RefreshAll();
            Check(2 == ledger.GetRefreshablePublisherCount(), "PL2 帧边界必须能重读两行");

            tm.Release();
        }

        Check(0 == ledger.GetPublisherCount(), "PL2 配方注册器与纹理管理器析构后必须全部注销");
        ledger.RefreshAll();
        Check(0 == ledger.GetRefreshablePublisherCount(), "PL2 析构后帧边界不得再重读旧表");

        // 反复创建/销毁超过发布者表容量（kMaxPublishers=64）：
        // 若注销缺失，表会被占满，后续发布开始被拒绝。
        for (int i = 0; i < 80; ++i)
        {
            TextureManager tm(nullptr);
            ::hgl::mtl::MaterialRecipeRegistry registry;
            RegisterOwnerRecipe(registry, tm);
            tm.Release();
        }

        Check(0 == ledger.GetPublisherCount(), "PL2 反复创建/销毁后不得残留发布者");
        Check(0 == ledger.GetPublishRejected(), "PL2 反复创建/销毁不得耗尽发布者表");

        ledger.RefreshAll();
        Check(0 == ledger.GetRefreshablePublisherCount(), "PL2 耗尽回归后帧边界必须干净");
    }

    // ── PL3：GeometryAssetRegistry ────────────────────────────────────────
    void TestGeometryRegistryLifetime()
    {
        auto &ledger = GetResourceTelemetryLedger();
        ledger.Reset();

        {
            GeometryAssetRegistry registry;

            if (!Check(RegisterTestGeometry(registry, "pl3"), "PL3 前置：几何资产必须登记成功"))
                return;

            Check(1 == ledger.GetPublisherCount(), "PL3 登记后账本必须恰有一个发布者");

            ledger.RefreshAll();
            Check(1 == ledger.GetRefreshablePublisherCount(), "PL3 帧边界必须能重读该发布者");
        }

        Check(0 == ledger.GetPublisherCount(), "PL3 注册器析构后发布者必须注销");
        ledger.RefreshAll();
        Check(0 == ledger.GetRefreshablePublisherCount(), "PL3 析构后帧边界不得再重读旧表");
        Check(0 == ledger.GetPublishRejected(), "PL3 正常登记不得产生拒绝");
    }

    // ── PL4：PrimitiveAssetRegistry 失败路径卫生 + 源码契约 ───────────────
    //
    // 装配链（BuildEntry → GetOrLoadURI）的几何创建设备绑定，CPU 无法真实发布
    // 图元行。这里验证两件事：
    //   1. 运行时：装配失败不得泄漏发布者（发布点若被挪到几何解析之前即红）；
    //   2. 源码契约：析构注销先于槽表关域，发布点在身份提交之后。
    // 真机装配验收留给 GPU 交接。
    void TestPrimitiveChainLifetime()
    {
        auto &ledger = GetResourceTelemetryLedger();
        ledger.Reset();

        {
            GeometryAssetRegistry geo;
            TextureManager tm(nullptr);
            ::hgl::mtl::MaterialRecipeRegistry recipes;

            if (!Check(RegisterOwnerRecipe(recipes, tm), "PL4 前置：配方注册必须成功"))
                return;

            PrimitiveAssetRegistry prims;
            prims.SetSources(&geo, &recipes);

            PrimitiveAssetSpec spec;
            spec.schema        = 1;
            spec.name          = "Telemetry.Primitive";
            spec.geometry_path = OS_TEXT("geo:builtin:cube");
            spec.recipe_name   = "Owner.Base";

            const auto before = ledger.GetPublisherCount();

            // 无设备 ⇒ 几何解析必须失败 ⇒ 装配必须失败。
            PrimitiveAsset *prim = prims.GetOrCreate(spec);
            Check(prim == nullptr, "PL4 无设备装配必须失败（几何创建设备绑定）");

            // 失败路径不得泄漏发布者：计数与装配前一致（配方 + 纹理表）。
            Check(before == ledger.GetPublisherCount(), "PL4 装配失败不得泄漏发布者");
            Check(0 == ledger.GetPublishRejected(), "PL4 装配失败不得产生发布拒绝");

            tm.Release();
        }

        Check(0 == ledger.GetPublisherCount(), "PL4 全链销毁后发布者必须全部注销");
        ledger.RefreshAll();
        Check(0 == ledger.GetRefreshablePublisherCount(), "PL4 销毁后帧边界必须干净");

        AnsiString prim_cpp;

        if (!ReadSource(OS_TEXT("src/Scene/vulkan/assets/PrimitiveAssetRegistry.cpp"), prim_cpp))
        {
            Check(false, "PL4 源码契约：必须能读到 PrimitiveAssetRegistry.cpp");
            return;
        }

        Check(SegmentOrdered(prim_cpp,
                             "PrimitiveAssetRegistry::~PrimitiveAssetRegistry()",
                             "PrimitiveAssetRegistry::Entry *PrimitiveAssetRegistry::FindEntry",
                             "GetResourceTelemetryLedger().Unpublish(this)",
                             "slot_map.CloseDomain()"),
              "PL4 析构必须先注销发布者再关闭槽表域");
        Check(SegmentOrdered(prim_cpp,
                             "PrimitiveAssetRegistry::Entry *PrimitiveAssetRegistry::BuildEntry",
                             "void PrimitiveAssetRegistry::Clear()",
                             "const PrimitiveHandle handle=tx.Commit();",
                             "GetResourceTelemetryLedger().Publish(this, slot_map"),
              "PL4 发布点必须在身份提交之后");
    }

    // ── PL5：跨上下文独立性 ───────────────────────────────────────────────
    void TestCrossContextIndependence()
    {
        auto &ledger = GetResourceTelemetryLedger();
        ledger.Reset();

        {
            GeometryAssetRegistry outer;

            if (!Check(RegisterTestGeometry(outer, "pl5-outer"), "PL5 前置：外层几何登记"))
                return;

            Check(1 == ledger.GetPublisherCount(), "PL5 外层登记后恰有一行");

            {
                GeometryAssetRegistry inner;

                if (!Check(RegisterTestGeometry(inner, "pl5-inner"), "PL5 前置：内层几何登记"))
                    return;

                Check(2 == ledger.GetPublisherCount(), "PL5 同类两表必须各占一行");
            }

            Check(1 == ledger.GetPublisherCount(), "PL5 销毁内层表不得注销外层发布者");

            ledger.RefreshAll();
            Check(1 == ledger.GetRefreshablePublisherCount(), "PL5 帧边界只重读幸存表");
            Check(1u == outer.GetHandleStats().live_count, "PL5 幸存表的身份必须不受影响");
        }

        Check(0 == ledger.GetPublisherCount(), "PL5 外层销毁后必须归零");

        // 跨类：销毁纹理表不得影响几何注册器的行。
        {
            GeometryAssetRegistry geo;

            if (!Check(RegisterTestGeometry(geo, "pl5-cross"), "PL5 前置：跨类几何登记"))
                return;

            {
                TextureAssetTable tex(nullptr);
                tex.GetOrCreateRenderTarget(OS_TEXT("PL5Rt"), OS_TEXT("color"));
                Check(2 == ledger.GetPublisherCount(), "PL5 跨类两表必须各占一行");
            }

            Check(1 == ledger.GetPublisherCount(), "PL5 跨类销毁不得互相影响");
            ledger.RefreshAll();
            Check(1 == ledger.GetRefreshablePublisherCount(), "PL5 跨类销毁后帧边界只读幸存行");
        }

        Check(0 == ledger.GetPublisherCount(), "PL5 跨类用例结束后必须归零");
    }

    // ── PL6：地址复用 ─────────────────────────────────────────────────────
    //
    // 账本按 owner 地址索引发布者行。若析构不注销，同一地址重建的新注册器会
    // 「复活」旧行：发布被当成更新，帧边界按旧域/旧代际重读。这里用固定池槽
    // 强制两次构造落在同一地址，验证旧行确实被移除、新发布按新行登记。
    void TestAddressReuse()
    {
        auto &ledger = GetResourceTelemetryLedger();
        ledger.Reset();

        FixedValuePool<RegistryStorage> pool;
        if (!Check(pool.Init(1), "PL6 前置：固定池初始化必须成功"))
            return;
        RegistryStorage *storage = pool.Acquire();
        if (!Check(storage != nullptr, "PL6 前置：必须取得固定池槽"))
            return;
        RegistrySlot slot(storage);
        GeometryAssetRegistry *first = slot.Create();

        if (!Check(RegisterTestGeometry(*first, "pl6-a"), "PL6 前置：第一次构造登记"))
        {
            return;
        }

        Check(1 == ledger.GetPublisherCount(), "PL6 第一次发布必须登记一行");

        slot.Clear();
        Check(0 == ledger.GetPublisherCount(), "PL6 析构后旧行必须注销");

        GeometryAssetRegistry *second = slot.Create();

        Check(static_cast<void *>(first) == static_cast<void *>(second),
              "PL6 前置：重建必须落在同一地址");
        Check(0 == ledger.GetPublisherCount(), "PL6 同地址重建不得复活旧行");

        if (!Check(RegisterTestGeometry(*second, "pl6-b"), "PL6 前置：第二次构造登记"))
        {
            return;
        }

        Check(1 == ledger.GetPublisherCount(), "PL6 新表发布必须按新行登记");

        ledger.RefreshAll();
        Check(1 == ledger.GetRefreshablePublisherCount(), "PL6 帧边界必须重读新行");
        Check(1u == second->GetHandleStats().live_count, "PL6 重读必须只见新表的一条身份");

        slot.Clear();
        Check(0 == ledger.GetPublisherCount(), "PL6 第二次析构后必须归零");

        ledger.RefreshAll();
        Check(0 == ledger.GetRefreshablePublisherCount(), "PL6 结束后帧边界必须干净");
    }

    // ── PL7：设备绑定发布者的源码契约 ─────────────────────────────────────
    //
    // GlobalSSBOBufferRegistry（构造函数私有，friend GraphModuleManager）与
    // RenderPass（析构调用 vkDestroyRenderPass）的注销点写在成员销毁之前，这一
    // **文本顺序**只能靠源码钉住；PL8 补的是同一实现在真机上的运行证据。
    void TestDeviceBoundSourceContracts()
    {
        AnsiString ssbo_cpp, ssbo_hdr, rp_cpp;

        if (!ReadSource(OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"), ssbo_cpp)
            || !ReadSource(OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"), ssbo_hdr)
            || !ReadSource(OS_TEXT("src/Render/Vulkan/VKRenderPass.cpp"), rp_cpp))
        {
            Check(false, "PL7 源码契约：必须能读到两个设备绑定发布者的源码");
            return;
        }

        // GlobalSSBOBufferRegistry：析构与 Release 各注销一次（幂等），且先于槽表失效。
        Check(CountOccurrences(ssbo_cpp, "GetResourceTelemetryLedger().Unpublish(this)") == 2,
              "PL7 SSBO 析构与 Release 必须各注销一次");
        Check(SegmentOrdered(ssbo_cpp,
                             "GlobalSSBOBufferRegistry::~GlobalSSBOBufferRegistry()",
                             "uint64_t GlobalSSBOBufferRegistry::NextInstanceGeneration()",
                             "GetResourceTelemetryLedger().Unpublish(this)",
                             "model_template_slots.CloseDomain()"),
              "PL7 SSBO 析构必须先注销发布者再关闭槽表域");
        Check(SegmentOrdered(ssbo_cpp,
                             "void GlobalSSBOBufferRegistry::Release()",
                             "bool GlobalSSBOBufferRegistry::CreatePool",
                             "GetResourceTelemetryLedger().Unpublish(this)",
                             "model_template_slots.InvalidateAll()"),
              "PL7 SSBO Release 必须先注销发布者再失效槽表");
        Check(CountOccurrences(ssbo_hdr, "GetResourceTelemetryLedger().Publish(this, model_template_slots") == 2,
              "PL7 SSBO 两个发布点必须都推送模板槽表");

        // RenderPass：析构里最后一次 Publish（live 归零）之后立即注销，再销毁 Vk 对象。
        Check(CountOccurrences(rp_cpp, "GetResourceTelemetryLedger().Unpublish(this)") == 1,
              "PL7 通道只在析构注销一次发布者");
        Check(SegmentOrdered(rp_cpp,
                             "RenderPass::~RenderPass()",
                             "Pipeline *RenderPass::CreatePipeline",
                             "GetResourceTelemetryLedger().Publish(this, pipeline_slots",
                             "GetResourceTelemetryLedger().Unpublish(this)"),
              "PL7 通道析构必须先推送终态再注销发布者");
        Check(SegmentOrdered(rp_cpp,
                             "RenderPass::~RenderPass()",
                             "Pipeline *RenderPass::CreatePipeline",
                             "GetResourceTelemetryLedger().Unpublish(this)",
                             "vkDestroyRenderPass"),
              "PL7 通道注销必须先于 VkRenderPass 销毁");
    }

    // ── PL8：GlobalSSBO / RenderPass 的真机有界生命周期探针 ─────────────────
    //
    // 配方与 TestBufferRetireGPU 同源：64x64 窗口 + 开 validation 的实例 + 真实设备，
    // 再经 GraphicsContext(device)->Initialize() 拿到**设备背书**的 GlobalSSBO 行池
    // （GraphModuleManager::GetOrCreate → SetGraphicsContext → OnGraphicsContextChanged
    // → InitializePools），以及能真正 vkCreateRenderPass 的 RenderPassManager。
    //
    // 探针要证的三件事，全部用运行期计数器说话：
    //   1. 真实发布：申请一行 ModelTemplate ⇒ 账本出现该 kind 的存活行（live==1），
    //      归还后归零 —— 与 CPU 侧手工 Publish 的 T/PL 用例同口径，但这次是生产入口。
    //   2. 真实销毁：通道经 Acquire → Release → DrainDeferredDestroy 走完整生命周期，
    //      其析构里的「最后一次 Publish → Unpublish → vkDestroyRenderPass」真机跑通。
    //   3. 注销先于槽表失效：Close() 到终态后 `GetStalePublisherRetireCount()` 增量恒为
    //      0。该计数只在「槽表已析构却仍挂着发布者」时累加（边界契约第 3 条），
    //      所以恒为 0 就是注销顺序成立的真机见证；发布者/可重读计数回到基线是同一事实
    //      的另一个方向。
    //
    // 覆盖不到的（见文件头限制记录）：真机在飞 GPU 退休（不跑帧循环/不等完成信号）。
    // 带存活管线的 RenderPass 已由 §2b 覆盖，图元成功装配链已由 §2c 覆盖。
    // 拿不到设备 ⇒ [SKIP]，按验收口径不算通过；设备就位后任何失败一律判红。
    struct DeviceProbe
    {
        Window         *win    = nullptr;
        Instance *inst   = nullptr;
        Device   *device = nullptr;

        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors       = 0;
        size_t   device_residual_objects = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TelemetryDeviceProbe"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TelemetryDeviceProbe"), validation, &cili);
            if (!inst)
            {
                delete validation;   // CreateInstance 失败时不接管所有权
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            return device != nullptr;
        }

        bool device_close_terminal = false;

        void Teardown()
        {
            if (device)
            {
                device->WaitIdle();
                SubmissionFaults::Clear();

                // 设备也走正式关闭协议（与 TestBufferRetireGPU 同口径）：直接 delete
                // 会绕过 Close，真机关闭路径上的退休/注销顺序就只剩源码契约而没有证据。
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                device_close_terminal = report.IsTerminalSuccess();
                device_residual_objects = device->GetTrackedObjectCount();
                GLogInfo(u8"[PL8] 设备关闭报告：%s", report.ToString().c_str());

                delete device;
                device = nullptr;
            }

            // validation 归实例所有，销毁实例前取快照（含关闭路径的错误）。
            if (validation) validation_errors = validation->TotalErrors();

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }
        }
    };

    void TestDeviceBoundLifetimeProbe()
    {
        auto &ledger = GetResourceTelemetryLedger();

        // 基线：PL1–PL6 已把各自的发布者清干净，账本此刻只剩别处的存量。
        ledger.RefreshAll();

        const int    base_publishers  = ledger.GetPublisherCount();
        const int    base_refreshable = ledger.GetRefreshablePublisherCount();
        const uint64 base_stale       = ledger.GetStalePublisherRetireCount();

        DeviceProbe probe;
        if (!probe.Setup())
        {
            probe.Teardown();
            Skip("建不出真实 Vulkan 设备（窗口/实例/设备任一环失败），真机生命周期未验证");
            return;
        }

        // GraphicsContext 析构按 fail-fast 契约 abort；一旦关闭未到终态，宁可丢弃
        // 所有权（泄漏一个上下文）也不把一次契约违约升级成整个套件的崩溃。
        hgl::AutoDelete<GraphicsContext> graphics { new GraphicsContext(probe.device) };

        auto close_terminal = [&probe, &graphics]() -> bool
        {
            if (probe.device)
            {
                DeviceCloseReport step;
                Check(probe.device->PrepareCloseGate(DeviceClosePolicy::Default()).status != DeviceCloseStatus::Error, "设备预检门不得以 Error 结束");
                Check(probe.device->CloseStopAdmissions(step), "关闭必须关闭提交准入");
                Check(probe.device->CloseResolveRecorded(step), "关闭必须解析已录制命令单元");
                Check(probe.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step), "关闭必须排空已提交工作");
                Check(probe.device->CloseQuiesce(step), "关闭必须证明静默");
            }

            // Blocked 不算终态，重试几次再判定；仍未终态则丢弃所有权（避免 fail-fast
            // abort），调用方必须 Check 返回值判红 —— 泄漏不折算成通过。
            for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
                graphics->Close();

            if (graphics->IsClosed())
                return true;

            const DeviceCloseReport &report = graphics->GetCloseReport();
            GLogError(u8"PL8 关闭未到终态：status=%d stage=%d，丢弃上下文所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        if (!graphics->Initialize())
        {
            Check(false, "PL8 设备已就位，GraphicsContext::Initialize() 必须完成（失败即缺陷，不算环境跳过）");
            Check(close_terminal(), "PL8 上下文必须关闭到终态（Initialize 失败退出路径）");
            probe.Teardown();
            return;
        }

        auto *ssbo = graphics->GetGlobalSSBOBufferRegistry();
        auto *rpm  = graphics->GetRenderPassManager();

        if (!ssbo || !ssbo->IsInitialized() || !rpm)
        {
            Check(false, "PL8 设备已就位，GlobalSSBO 行池与 RenderPassManager 必须就绪（失败即缺陷，不算环境跳过）");
            Check(close_terminal(), "PL8 上下文必须关闭到终态（池未就绪退出路径）");
            probe.Teardown();
            return;
        }

        // ── 1. 真实 SSBO 发布者 ────────────────────────────────────────────
        const uint32_t template_row = ssbo->Acquire(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
        if (template_row == ActiveRowPool::InvalidRowID)
        {
            Check(false, "PL8 设备池已初始化，ModelTemplate 行申请必须成功（失败即缺陷，不算环境跳过）");
            Check(close_terminal(), "PL8 上下文必须关闭到终态（行申请失败退出路径）");
            probe.Teardown();
            return;
        }

        Check(ssbo->IsInitialized() && ssbo->AreAdmissionsOpen(),
              "PL8 真实池必须已初始化且准入开闸");

        const auto template_row_view = ledger.Get(ResourceKind::ModelTemplate);
        Check(ResourceKind::ModelTemplate == template_row_view.kind
              && template_row_view.live >= 1,
              "PL8 真实模板行必须在账本留下存活发布者行");
        Check(ledger.GetPublisherCount() > base_publishers
              && ledger.GetRefreshablePublisherCount() >= base_refreshable,
              "PL8 真实发布后发布者计数必须上升");

        // 归还 ⇒ 身份失效 ⇒ 第二次 Publish 把 live 推回 0（生产入口，非手工喂数）。
        Check(ssbo->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_row),
              "PL8 真实模板行归还必须被受理");
        ledger.RefreshAll();
        Check(0 == ledger.Get(ResourceKind::ModelTemplate).live,
              "PL8 归还后真实模板行存活数必须归零");

        // 行区间租约：析构即归还，必须**在关闭之前**结束（生产里由消费者持有）。
        {
            GlobalSSBORowRangeLease custom = ssbo->AcquireCustomDataRow();
            Check(!custom.IsValid() || custom.GetRowCount() >= 1,
                  "PL8 自定义数据租约要么有效要么干净失败");
        }

        // ── 2. 真实 RenderPass 生命周期 ────────────────────────────────────
        RenderPass *rp = rpm->AcquireDepthOnlyRenderPass(VK_FORMAT_D32_SFLOAT);
        if (!rp)
        {
            Check(false, "PL8 真实设备必须能建 D32_SFLOAT depth-only 通道（失败即缺陷，不算环境跳过）");
            Check(close_terminal(), "PL8 上下文必须关闭到终态（通道创建失败退出路径）");
            probe.Teardown();
            return;
        }

        const RenderPassHandle rp_handle = rpm->HandleOf(rp);
        Check(rp_handle.IsValid() && rpm->IsHandleAlive(rp_handle) && 1 == rpm->GetLiveCount(),
              "PL8 真机通道必须有存活身份");

        Check(rpm->ReleaseRenderPass(rp_handle), "PL8 真机通道关闭必须被受理");
        Check(!rpm->IsHandleAlive(rp_handle), "PL8 通道身份必须在关闭后立即失效");
        rpm->DrainDeferredDestroy();
        Check(0 == rpm->GetLiveCount() && 0 == rpm->GetBorrowedCount(),
              "PL8 收割后不得留下通道载荷或借用");

        ledger.RefreshAll();
        Check(0 == ledger.GetStalePublisherRetireCount() - base_stale,
              "PL8 通道析构的 Publish/Unpublish 序列不得留下失效租约");

        // ── 2b. 真机管线：ShaderProgram → pipeline_slots 账本发布（C1）──────────
        // 生产里唯一把管线登记进 pipeline_slots 并发布账本的入口是
        // RenderPass::CreatePipeline(ShaderProgram*, config)。这里走完整材质链
        // （领域后端 + GLSL 现编 + pass-profile 选择）在真机上建出一根管线，验证
        // 身份/账本发布/跨通道隔离/释放收割，补齐 PL7 仅源码契约的管线缺口。
        // 发行形态（ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）无编译器，整段不编入。
#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
        do
        {
            auto *spm = graphics->GetMaterialManager();
            if (!spm)
            {
                Check(false, "PL8 设备已就位，ShaderProgramManager 必须就绪（失败即缺陷）");
                break;
            }

            ShaderProgram *program     = nullptr;
            RenderPass    *pass        = nullptr;
            bool           compiler_up = false;
            bool           backend_up  = false;

            // 任一失败分支统一收尾：先通道（析构连带销毁其管线）→ 程序 → 后端 → 编译器。
            auto cleanup = [&]()
            {
                if (pass)
                {
                    rpm->ReleaseRenderPass(rpm->HandleOf(pass));
                    rpm->DrainDeferredDestroy();
                    pass = nullptr;
                }
                if (program) { spm->Release(program); program = nullptr; }
                if (backend_up) { ::hgl::mtl::UninstallDomainShaderBuildBackend(); backend_up = false; }
                if (compiler_up) { CloseShaderCompiler(); compiler_up = false; }
            };

            // 编译器插件 + 领域后端：生产由 AppFramework 显式安装，
            // GraphicsContext::Initialize 不装，探针必须自己接线（cwd=仓库根）。
            compiler_up = InitShaderCompiler();
            if (!Check(compiler_up, "PL8 GLSLCompiler 插件必须可加载（失败即缺陷，不算环境跳过）"))
            {
                cleanup();
                break;
            }
            ::hgl::mtl::InstallDomainShaderBuildBackend();
            backend_up = true;

            // 最小零资源配方：UnlitSolid 纯色。领域契约编译期内建（MaterialDomain.cpp
            // constexpr 表），无需挂载 ShaderLibrary 包裹即可解析；GLSL 发射读物理根。
            ::hgl::mtl::MaterialRecipe recipe;
            recipe.domain = ::hgl::mtl::MaterialDomain::UnlitSolid;
            ::hgl::mtl::NormalizeRecipe(recipe);

            const GeometryVertexFormat gvf = GetStandardGeometryVertexFormat();

            ::hgl::mtl::MaterialBuildRequest request;
            request.recipe                 = recipe;
            request.primitive_type         = PrimitiveType::Triangles;
            request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(&gvf);
            request.shader_program_purpose = ::hgl::mtl::ShaderProgramPurpose::ForwardColor;

            ::hgl::mtl::ResolvedMaterial definition{};
            if (!Check(::hgl::mtl::ResolveMaterialFromRecipe(recipe, definition),
                       "PL8 UnlitSolid 配方必须可解析（领域契约编译期内建，失败即缺陷）"))
            {
                cleanup();
                break;
            }
            // pass-profile 必须由调用方预选：AcquireShaderProgram 内部
            // ResolveRuntimePassProfileRequest 拒绝 profile_id==Unknown。
            if (!Check(SelectCurrentScenePassProfileRequest(definition, request, request.render_template_request),
                       "PL8 ForwardColor pass-profile 选择必须成功（失败即缺陷）"))
            {
                cleanup();
                break;
            }

            program = spm->AcquireShaderProgram(request);
            if (!Check(program != nullptr,
                       "PL8 真机必须能现编出 UnlitSolid ShaderProgram（失败即缺陷）"))
            {
                cleanup();
                break;
            }

            const int publishers_before_pass = ledger.GetPublisherCount();

            // ForwardColor 需颜色附件：1 color(R8G8B8A8) + depth(D32)。
            RenderAttachmentInfo rbi(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT);
            pass = rpm->AcquireRenderPass(&rbi);
            if (!Check(pass != nullptr,
                       "PL8 真机必须能建 R8G8B8A8+D32 颜色通道（失败即缺陷）"))
            {
                cleanup();
                break;
            }

            ::hgl::mtl::MaterialPipelineConfig config;
            Pipeline *pipeline = pass->CreatePipeline(program, config);
            if (!Check(pipeline != nullptr,
                       "PL8 真机必须能由 ShaderProgram 建出管线（失败即缺陷）"))
            {
                cleanup();
                break;
            }

            // 身份 + 账本发布（生产入口，非手工喂数）。
            const PipelineHandle ph = pass->HandleOfPipeline(pipeline);
            Check(ph.IsValid() && pass->ResolvePipeline(ph) == pipeline,
                  "PL8 真机管线必须有存活身份且可解析回原指针");
            Check(1 == pass->GetPipelineLiveCount(),
                  "PL8 真机通道管线存活数必须为 1");
            Check(pass->IsPipelineCurrent(ph, pipeline),
                  "PL8 真机管线 IsPipelineCurrent 必须命中");

            ledger.RefreshAll();
            const auto pipe_view = ledger.Get(ResourceKind::Pipeline);
            Check(ResourceKind::Pipeline == pipe_view.kind && pipe_view.live >= 1,
                  "PL8 真机管线必须在账本留下存活 Pipeline 发布者行");
            Check(ledger.GetPublisherCount() > publishers_before_pass,
                  "PL8 真机通道（pipeline_slots）发布后发布者计数必须上升");

            // 跨通道身份隔离（defect-5 真机口径）：它通道查同一管线指针必须无身份。
            RenderPass *other = rpm->AcquireDepthOnlyRenderPass(VK_FORMAT_D32_SFLOAT);
            if (other)
            {
                Check(!other->HandleOfPipeline(pipeline).IsValid(),
                      "PL8 跨通道 HandleOfPipeline 必须隔离（它通道管线无身份）");
                rpm->ReleaseRenderPass(rpm->HandleOf(other));
                rpm->DrainDeferredDestroy();
            }

            // 释放 ⇒ 身份失效 ⇒ 收割 ⇒ 账本归零。
            Check(pass->ReleasePipeline(ph), "PL8 真机管线释放必须被受理");
            Check(pass->ResolvePipeline(ph) == nullptr,
                  "PL8 管线身份必须在释放后解析不到（代际失效）");
            pass->DrainDeferredPipelines();
            Check(0 == pass->GetPipelineLiveCount(),
                  "PL8 收割后通道管线存活数必须归零");
            ledger.RefreshAll();
            Check(0 == ledger.Get(ResourceKind::Pipeline).live,
                  "PL8 管线释放收割后账本 Pipeline 存活数必须归零");

            // 归还程序 + 通道 + 后端 + 编译器，恢复 §2b 前的发布者水平。
            // 注意：此时 GraphicsContext 仍存活，其管理器槽表发布者本就在
            // base_publishers（建上下文之前的快照）之上，故以 §2b 前水平为基线。
            cleanup();
            ledger.RefreshAll();
            Check(publishers_before_pass == ledger.GetPublisherCount(),
                  "PL8 真机管线全生命周期结束后发布者必须回到 §2b 前水平");
            Check(0 == ledger.GetStalePublisherRetireCount() - base_stale,
                  "PL8 真机管线生命周期不得留下失效租约");
        } while (false);
#endif

        // ── 2c. 真机图元装配链：GetOrCreate 成功装配 → 依赖边 + 遥测发布 →
        //        Clear() 摘边/失效（C2）──────────────────────────────────────
        // 生产唯一装配入口 PrimitiveAssetRegistry::GetOrCreate(spec)：几何走
        // GeometryAssetRegistry（builtin 预设需真机建 GPU 缓冲），配方走
        // MaterialRecipeRegistry::FindByName。RegisterEntry 在同一事务里登记
        // 「图元→几何」权威边并发布账本；Clear() 先按 dependent 身份摘出边再失效
        // 身份；析构先 Unpublish 再销毁槽表（后者由 §3 关闭的发布者归零 + 0 残影
        // 硬判据兜底验证）。本段只依赖设备 + 几何 + 配方，不需要着色程序，
        // dev/release 均编入。
        do
        {
            auto *prim = graphics->GetPrimitiveAssetRegistry();
            auto *geo  = graphics->GetGeometryAssetRegistry();
            auto *rcp  = graphics->GetMaterialRecipeRegistry();
            auto *dep  = graphics->GetResourceDependencyGraph();
            if (!prim || !geo || !rcp || !dep)
            {
                Check(false, "PL8 设备已就位，图元/几何/配方注册器与依赖图必须就绪（失败即缺陷）");
                break;
            }

            // 最小 UnlitSolid 配方（无纹理）：注册进生产配方表，供 FindByName 解析。
            constexpr char kSolidRecipe[] =
                "schema = 1\n"
                "name = \"PL8.Solid\"\n"
                "domain = \"UnlitSolid\"\n";
            if (!Check(rcp->RegisterRecipeSource(OS_TEXT("pl8-c2"),
                                                 kSolidRecipe,
                                                 static_cast<int>(strlen(kSolidRecipe)),
                                                 graphics->GetTextureManager()),
                       "PL8 UnlitSolid 配方必须可注册（失败即缺陷）"))
                break;

            const int publishers_before_prim = ledger.GetPublisherCount();

            PrimitiveAssetSpec spec;
            spec.schema         = 1;
            spec.name           = "pl8cube";
            spec.geometry_path  = OS_TEXT("geo:builtin:cube");
            spec.recipe_name    = "PL8.Solid";
            spec.primitive_type = PrimitiveType::Triangles;

            PrimitiveAsset *asset = prim->GetOrCreate(spec);
            if (!Check(asset != nullptr,
                       "PL8 真机必须能经 GetOrCreate 装配图元（几何+配方，失败即缺陷）"))
                break;

            // 身份 + 依赖边（生产入口，非手工喂数）。
            const PrimitiveHandle ph = prim->HandleOf(asset);
            Check(ph.IsValid() && prim->Resolve(ph) == asset,
                  "PL8 装配出的图元必须有存活身份且可解析回原指针");
            Check(1 == prim->GetCount(), "PL8 装配后图元表必须恰有一条");

            const GeometryHandle gh = asset->GetGeometryHandle();
            Check(gh.IsValid(), "PL8 装配必须定格权威几何身份");
            const ResourceRef geo_ref = ResourceRef::Of(gh);
            Check(1u == dep->DependentCount(geo_ref),
                  "PL8 装配必须在同一事务登记「图元→几何」依赖边");

            // 遥测发布：Primitive 大类出现存活行，发布者计数上升。
            ledger.RefreshAll();
            const auto prim_view = ledger.Get(ResourceKind::Primitive);
            Check(ResourceKind::Primitive == prim_view.kind && prim_view.live >= 1,
                  "PL8 装配必须在账本留下存活 Primitive 发布者行");
            const int publishers_after_prim = ledger.GetPublisherCount();
            Check(publishers_after_prim > publishers_before_prim,
                  "PL8 图元槽表发布后发布者计数必须上升");

            // Clear()：先摘出边（几何卸载准入不再被早已不存在的图元阻塞），再失效身份。
            PrimitiveAssetRegistryTestAccess::Clear(*prim);
            Check(0u == dep->DependentCount(geo_ref),
                  "PL8 Clear 必须先摘掉图元→几何出边（否则几何永远卸载不掉）");
            Check(prim->Resolve(ph) == nullptr,
                  "PL8 Clear 后图元身份必须代际失效");
            Check(0 == prim->GetCount(), "PL8 Clear 后图元表必须为空");

            // Clear ≠ 注销：槽表发布者仍登记（live 归零），析构才 Unpublish（§3 验证）。
            ledger.RefreshAll();
            Check(0 == ledger.Get(ResourceKind::Primitive).live,
                  "PL8 Clear 后账本 Primitive 存活数必须归零");
            Check(publishers_after_prim == ledger.GetPublisherCount(),
                  "PL8 Clear 不得注销发布者（注销在析构，先于槽表销毁）");
            Check(0 == ledger.GetStalePublisherRetireCount() - base_stale,
                  "PL8 图元装配/清域不得留下失效租约");
        } while (false);

        // ── 2d. 图元退休状态机（c43c）：借用跨退休不得提前销毁 ─────────────
        //
        // 旧判据用 `BorrowCountOf(已失效句柄)` 决定能否销毁：`ReleaseSlot` 的
        // `DeferredUses` 已让身份失效，该查询恒为 0 ⇒ 借用还在就 delete Entry、
        // 摘掉 `primitive.geometry` 边。本段用真机装配出的条目钉住正确行为。
        do
        {
            auto *prim = graphics->GetPrimitiveAssetRegistry();
            auto *rcp  = graphics->GetMaterialRecipeRegistry();
            auto *dep  = graphics->GetResourceDependencyGraph();
            if (!prim || !rcp || !dep)
            {
                Check(false, "PL9 图元退休用例需要图元/配方注册器与依赖图");
                break;
            }

            constexpr char kSolidRecipe2[] =
                "schema = 1\n"
                "name = \"PL9.Solid\"\n"
                "domain = \"UnlitSolid\"\n";
            if (!Check(rcp->RegisterRecipeSource(OS_TEXT("pl9-c2"), kSolidRecipe2,
                                                 static_cast<int>(strlen(kSolidRecipe2)),
                                                 graphics->GetTextureManager()),
                       "PL9 配方必须可注册"))
                break;

            auto make_spec = [](const char *name)
            {
                PrimitiveAssetSpec spec;
                spec.schema         = 1;
                spec.name           = name;
                spec.geometry_path  = OS_TEXT("geo:builtin:cube");
                spec.recipe_name    = "PL9.Solid";
                spec.primitive_type = PrimitiveType::Triangles;
                return spec;
            };

            // ① 借用跨越单条退休：身份必须保持存活，条目与出边都不得提前拆除。
            {
                PrimitiveAsset *asset = prim->GetOrCreate(make_spec("pl9cube"));
                if (!Check(asset != nullptr, "PL9-1 必须能装配图元"))
                    break;

                const PrimitiveHandle ph = prim->HandleOf(asset);
                const ResourceRef geo_ref = ResourceRef::Of(asset->GetGeometryHandle());
                if (!Check(ph.IsValid() && geo_ref.IsValid(), "PL9-1 身份与几何边必须成立"))
                    break;

                auto held = prim->BorrowPrimitive(ph);
                if (!Check(held.IsValid() && held.Get() == asset, "PL9-1 前置借用必须成功"))
                    break;

                Check(prim->RequestRelease(ph) == RetireAcceptStatus::Accepted,
                      "PL9-1 借用中仍可受理退休（只关准入）");
                Check(prim->IsClosing(ph), "PL9-1 已受理退休必须报 closing");
                Check(!prim->BorrowPrimitive(ph), "PL9-1 已受理退休必须拒绝新借用");

                Check(0u == prim->PumpRetirement(), "PL9-1 借用未归不得销毁条目");
                Check(prim->Resolve(ph) == asset, "PL9-1 延迟期身份必须仍存活（判活依据）");
                Check(1u == prim->DeferredEntryCount(), "PL9-1 借用中的条目必须进延迟表");
                Check(held.Get() == asset, "PL9-1 泵动后借用载荷必须仍可读");
                Check(1u == dep->DependentCount(geo_ref),
                      "PL9-1 延迟期不得摘掉图元→几何边（否则几何可被卸载）");

                Check(0u == prim->PumpRetirement(), "PL9-1 重复泵动不得提前销毁");
                Check(held.Get() == asset, "PL9-1 重复泵动后借用载荷必须仍可读");

                held.Reset();
                Check(1u == prim->PumpRetirement(), "PL9-1 借用归还后必须恰好销毁一次");
                Check(0u == prim->DeferredEntryCount(), "PL9-1 收敛后延迟表必须清空");
                Check(0u == dep->DependentCount(geo_ref), "PL9-1 销毁前必须摘掉图元→几何边");
                Check(prim->Resolve(ph) == nullptr, "PL9-1 收敛后身份必须失效");
                Check(0u == prim->PumpRetirement(), "PL9-1 收敛后泵动不得再销毁任何条目");
            }

            // ② 份额门：持份额挡住退休，归还后收敛。
            {
                PrimitiveAsset *asset = prim->GetOrCreate(make_spec("pl9cube2"));
                if (!Check(asset != nullptr, "PL9-2 必须能装配图元"))
                    break;

                const PrimitiveHandle ph = prim->HandleOf(asset);
                ResourceHolderShare<PrimitiveAssetTag> share;

                if (!Check(prim->AcquireShare(ph, share), "PL9-2 份额必须发行"))
                    break;

                Check(prim->RequestRelease(ph) == RetireAcceptStatus::Accepted,
                      "PL9-2 有份额仍可受理退休（只关准入）");

                ResourceHolderShare<PrimitiveAssetTag> late_share;
                Check(!prim->AcquireShare(ph, late_share),
                      "PL9-2 已受理退休必须拒绝新份额");

                // R3-a：新消费者被拒，但**已有份额**的持有者必须仍能读。
                Check(!prim->BorrowPrimitive(ph),
                      "PL9-2 无凭据借用必须被关闭门拒绝");

                {
                    auto existing = prim->BorrowPrimitiveForShare(ph, share);
                    Check(existing.IsValid() && existing.Get() == asset,
                          "PL9-2 既有份额持有者必须仍可借用（退休等待期内不得失去读取能力）");
                }

                // 凭据与身份不匹配（空份额 / 别的句柄）⇒ 不得放行。
                {
                    ResourceHolderShare<PrimitiveAssetTag> no_share;
                    Check(!prim->BorrowPrimitiveForShare(ph, no_share),
                          "PL9-2 无份额凭据不得借用");
                }

                Check(0u == prim->PumpRetirement(), "PL9-2 有在世份额时不得退休");
                Check(prim->Resolve(ph) == asset, "PL9-2 有份额时必须保留条目");

                const HolderReleaseStatus released = share.Release();
                Check(released == HolderReleaseStatus::Released
                   || released == HolderReleaseStatus::ReleasedLast,
                      "PL9-2 份额归还必须被受理（不得 HandoffDeferred/StaleShare）");

                Check(1u == prim->PumpRetirement(), "PL9-2 份额归还后必须恰好退休一次");
                Check(prim->Resolve(ph) == nullptr, "PL9-2 收敛后身份必须失效");
            }

            // ③ Clear：借用中的条目只能转延迟，不得直接销毁或提前失效身份。
            {
                PrimitiveAsset *asset = prim->GetOrCreate(make_spec("pl9cube3"));
                if (!Check(asset != nullptr, "PL9-3 必须能装配图元"))
                    break;

                const PrimitiveHandle ph = prim->HandleOf(asset);
                const ResourceRef geo_ref = ResourceRef::Of(asset->GetGeometryHandle());

                auto held = prim->BorrowPrimitive(ph);
                if (!Check(held.IsValid() && held.Get() == asset, "PL9-3 前置借用必须成功"))
                    break;

                PrimitiveAssetRegistryTestAccess::Clear(*prim);

                Check(prim->Resolve(ph) == asset, "PL9-3 Clear 借用中的身份必须保留");
                Check(prim->DeferredEntryCount() == 1u, "PL9-3 Clear 必须把借用中的条目转入延迟表");
                Check(held.Get() == asset, "PL9-3 Clear 后借用载荷必须仍可读");
                Check(1u == dep->DependentCount(geo_ref), "PL9-3 Clear 延迟期不得摘边");
                Check(0u == prim->PumpRetirement(), "PL9-3 Clear 后借用未归仍不得销毁");

                held.Reset();
                Check(1u == prim->PumpRetirement(), "PL9-3 借用归还后必须收敛");
                Check(0u == prim->DeferredEntryCount(), "PL9-3 收敛后延迟表必须清空");
                Check(0 == prim->GetCount(), "PL9-3 收敛后图元表必须为空");
                Check(0u == dep->DependentCount(geo_ref), "PL9-3 收敛后必须摘掉图元→几何边");
                Check(prim->Resolve(ph) == nullptr, "PL9-3 收敛后身份必须失效");
            }
        } while (false);

        // ── 3. 关闭：注销必须先于槽表/设备对象死亡 ─────────────────────────
        Check(close_terminal(), "PL8 上下文必须关闭到终态");

        // 图元/几何注册器非模块，Close() 只 Clear 不注销；其 Unpublish 在析构里
        // 先于槽表销毁（C2 的「销毁时注销先于槽表销毁」）。显式析构上下文兑现该
        // 顺序，再验发布者归零——否则 §2c 装配发布的图元行会 linger 到自然析构。
        graphics = nullptr;
        ledger.RefreshAll();

        Check(base_publishers == ledger.GetPublisherCount()
              && base_refreshable == ledger.GetRefreshablePublisherCount(),
              "PL8 关闭后真实发布者必须全部注销");
        Check(0 == ledger.GetStalePublisherRetireCount() - base_stale,
              "PL8 关闭路径不得出现「槽表已死仍挂发布者」");
        Check(0 == ledger.Get(ResourceKind::ModelTemplate).live,
              "PL8 关闭后模板行存活数必须为 0");

        probe.Teardown();
        Check(probe.device_close_terminal, "PL8 真机设备必须经正式 Close 到达终态");
        Check(probe.device_residual_objects == 0,
              "PL8 设备 Close 后追踪对象数必须为 0（不得残留存活 Vk 对象）");
        Check(probe.validation_errors == 0u,
              "PL8 0 Validation Error：验证层全程（含关闭路径）不得报任何错误");
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceTelemetryProductionLifetime"));

    TestTextureTableLifetime();
    TestRecipeRegistryLifetime();
    TestGeometryRegistryLifetime();
    TestPrimitiveChainLifetime();
    TestCrossContextIndependence();
    TestAddressReuse();
    TestDeviceBoundSourceContracts();
    TestDeviceBoundLifetimeProbe();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceTelemetryProductionLifetime: %d 项通过, %d 项失败 ===",
                  g_passed, g_failed);
        return 1;
    }

    if (g_skipped != 0)
    {
        // 跳过 ≠ 通过：无设备环境下真机生命周期这一段就是没有证据。
        GLogWarning(u8"=== TestResourceTelemetryProductionLifetime: %d 项通过, "
                    u8"%d 项跳过（设备绑定生命周期未验证，不计入通过）===",
                    g_passed, g_skipped);
        return 0;
    }

    GLogInfo(u8"=== TestResourceTelemetryProductionLifetime: %d 项全部通过 ===", g_passed);
    return 0;
}