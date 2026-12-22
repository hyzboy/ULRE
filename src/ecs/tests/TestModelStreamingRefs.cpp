// TestModelStreamingRefs.cpp —— rh4-model-streaming：流送跨帧只持身份，按借用解析
//
// 背景（inventory「组件层」行 + `ModelAssetRegistry` 的身份层契约 rh4-model-owner）：
// 模型装配是**异步跨帧**的（读盘 → 计划单 → 骨架 → 几何 → 材质），而
// `ModelRefComponent::asset` 与 `ModelStreamingSystem::AssetStream::asset` 都保存了
// registry 的**裸指针**。身份层落地时已经把规则写在表上：
//
//   `GetAssets()` / `Find()` 返回的裸指针只在「同一次调用内、表未被改动」的前提下
//   有效；跨帧持有必须换成 `ModelAssetHandle` + `BorrowModelAsset()`。
//
// 存裸指针的后果不是"偶尔崩"，而是**静默用到已被回收的对象**：`Clear()` 之后
// 指针既不相等也不为空的比较毫无意义（旧实现只能靠 `GetAssets().Contains(ptr)`
// 兜，而这本身要求 ptr 仍是有效指针或恰好不在表里 —— 语义上是「拿悬垂值去查表」）。
//
// 本测试钉住的语义：
//   MR-1 行为：身份 → 借用的基本语义（借用扣留载荷、身份立即失效、归还后交出）；
//   MR-2 行为：`Clear()` 后旧身份解析为空（消费方必须 fail-closed），新请求换代；
//   MR-3 行为：无默认表时身份入口返回无效句柄（不伪造身份）；
//   MR-4 契约：组件与流结构都只存身份；流管理按身份判活；装配整段持租约；
//   MR-5 契约：材质行来源回调收身份而不是裸指针。
//
// 运行：`TestModelStreamingRefs`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/scene/vulkan/assets/ModelAsset.h>
#include "LifecycleTestAccess.h"
#include <hgl/ecs/components/ModelRefComponent.h>
#include <hgl/ecs/support/assembly/ModelAssemblyStage.h>
#include <hgl/ecs/systems/render/streaming/ModelStreamingSystem.h>
#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;

    AnsiString g_fail_log;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestModelStreamingRefs 失败（阶段 %d）: %s", g_phase, what);

            g_fail_log += AnsiString("[phase ");
            g_fail_log += AnsiString::numberOf(g_phase);
            g_fail_log += "] ";
            g_fail_log += what;
            g_fail_log += "\n";
        }
        else
        {
            ++g_passed;
        }

        return ok;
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

    bool Contains(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    // ── MR-1 身份 → 借用的基本语义 ────────────────────────────────────────
    void TestBorrowHoldsPayload()
    {
        g_phase = 1;

        scene::ModelAssetRegistry registry;
        scene::SetDefaultModelAssetRegistry(&registry);

        const ModelAssetHandle handle =
            scene::RequestModelAssetHandle(AnsiString("pack(res):Probe/Refs.Hold.Scene.model"));

        if (!Check(handle.IsValid(), "MR-1 身份入口在默认表登记后必须给出有效身份"))
        {
            scene::SetDefaultModelAssetRegistry(nullptr);
            return;
        }

        Check(registry.IsModelAssetHandleAlive(handle), "MR-1 身份在表内可解析");

        {
            scene::ModelAssetRegistry::ModelAssetBorrow borrow =
                registry.BorrowModelAsset(handle);

            Check(borrow && borrow.Get() != nullptr, "MR-1 借用拿到载荷");

            scene::ModelAssetRegistryTestAccess::Clear(registry);

            Check(!registry.IsModelAssetHandleAlive(handle),
                  "MR-1 Clear 之后身份必须立即失效");
            Check(borrow && borrow.Get() != nullptr,
                  "MR-1 借用期内 Clear 只能推迟销毁，载荷仍可读");
        }

        scene::SetDefaultModelAssetRegistry(nullptr);
    }

    // ── MR-2 Clear 后旧身份解析为空、新请求换代 ───────────────────────────
    void TestIdentityFailsClosed()
    {
        g_phase = 2;

        scene::ModelAssetRegistry registry;
        scene::SetDefaultModelAssetRegistry(&registry);

        const ModelAssetHandle first =
            scene::RequestModelAssetHandle(AnsiString("pack(res):Probe/Refs.Close.Scene.model"));

        if (!Check(first.IsValid(), "MR-2 首次请求给出有效身份"))
        {
            scene::SetDefaultModelAssetRegistry(nullptr);
            return;
        }

        scene::ModelAssetRegistryTestAccess::Clear(registry);

        const scene::ModelAssetRegistry::ModelAssetBorrow stale =
            registry.BorrowModelAsset(first);

        Check(!stale, "MR-2 陈旧身份借用必须失败（消费方据此 fail-closed）");
        Check(!registry.IsModelAssetHandleAlive(first),
              "MR-2 陈旧身份不得报告存活");

        const ModelAssetHandle second =
            scene::RequestModelAssetHandle(AnsiString("pack(res):Probe/Refs.Close.Scene.model"));

        Check(second.IsValid(), "MR-2 清表后重新请求给出有效身份");
        Check(second != first, "MR-2 重建后的身份不得等于旧身份");
        Check(registry.BorrowModelAsset(second) && !registry.BorrowModelAsset(first),
              "MR-2 新身份可借用、旧身份仍不可借用");

        scene::SetDefaultModelAssetRegistry(nullptr);
    }

    // ── MR-3 无默认表不伪造身份 ───────────────────────────────────────────
    void TestNoRegistryNoIdentity()
    {
        g_phase = 3;

        scene::SetDefaultModelAssetRegistry(nullptr);

        const ModelAssetHandle handle =
            scene::RequestModelAssetHandle(AnsiString("pack(res):Probe/Refs.None.Scene.model"));

        Check(!handle.IsValid(), "MR-3 默认表未登记时必须返回无效身份");
    }

    // ── MR-4 组件与流结构只存身份 ─────────────────────────────────────────
    void TestStructureContract(const AnsiString &component_header,
                               const AnsiString &system_header,
                               const AnsiString &system_impl,
                               const AnsiString &assembly_header,
                               const AnsiString &assembly_impl)
    {
        g_phase = 4;

        Check(!Contains(component_header, "scene::ModelAsset *asset"),
              "MR-4 组件不得再存裸资产指针");
        Check(Contains(component_header, "ModelAssetHandle asset_handle"),
              "MR-4 组件必须存身份");

        Check(!Contains(system_header, "scene::ModelAsset *asset = nullptr"),
              "MR-4 流结构不得再存裸资产指针");
        Check(Contains(system_header, "ModelAssetHandle handle;"),
              "MR-4 流结构必须存身份");
        Check(Contains(system_header, "FindStream(const ModelAssetHandle handle)"),
              "MR-4 按身份查流");
        Check(Contains(system_header, "EnsureStream(const ModelAssetHandle handle"),
              "MR-4 按身份建流");

        Check(!Contains(system_impl, "stream->asset"),
              "MR-4 实现不得再经流结构访问裸资产指针");
        Check(Contains(system_impl, "registry->IsModelAssetHandleAlive(stream->handle)"),
              "MR-4 流淘汰必须按身份判活，而不是「指针是否还在表里」");
        Check(Contains(system_impl, "registry->BorrowModelAsset(stream->handle)"),
              "MR-4 推进每帧必须按身份借用解析");
        Check(Contains(system_impl, "registry->HandleOf(asset)")
           && Contains(system_impl, "EnsureStream(handle, asset->GetRequestEpoch())"),
              "MR-4 建流必须当场把指针折成身份");

        Check(Contains(assembly_impl, "registry->BorrowModelAsset(ref.asset_handle)"),
              "MR-4 装配必须按身份借用");
        Check(Contains(assembly_impl, "ModelAssetBorrow asset_borrow"),
              "MR-4 装配必须把租约活到整段结束（不是取一次指针就撒手）");
        Check(!Contains(assembly_impl, "scene::ModelAsset *asset = ref.asset"),
              "MR-4 装配不得直接从组件取裸指针");
        Check(Contains(assembly_impl, "ref.asset_handle = registry->RequestHandle(ref.uri)"),
              "MR-4 请求必须当场折成身份");
        Check(!Contains(assembly_impl, "scene::RequestModelAssetHandle("),
              "MR-4 装配驱动不得走进程默认表请求：请求/取身份/借用必须同一个 registry");
    }

    // ── MR-5 材质行来源回调收身份 ─────────────────────────────────────────
    void TestProviderContract(const AnsiString &assembly_header,
                              const AnsiString &assembly_impl,
                              const AnsiString &system_impl)
    {
        g_phase = 5;

        Check(Contains(assembly_header, "ModelAssetHandle handle,"),
              "MR-5 行来源回调必须收身份");
        Check(!Contains(assembly_header, "scene::ModelAsset *asset,"),
              "MR-5 行来源回调不得再收裸指针");
        Check(Contains(assembly_impl, "provider.resolve(provider.user, ref.asset_handle"),
              "MR-5 装配必须把身份交给回调");
        Check(Contains(system_impl, "FindStream(handle)"),
              "MR-5 宿主按身份找流");
    }
}

int main(int, char **)
{
    AnsiString component_header;
    AnsiString system_header;
    AnsiString system_impl;
    AnsiString assembly_header;
    AnsiString assembly_impl;

    if (!ReadSource(OS_TEXT("inc/hgl/ecs/components/ModelRefComponent.h"), component_header)
     || !ReadSource(OS_TEXT("inc/hgl/ecs/systems/render/streaming/ModelStreamingSystem.h"), system_header)
     || !ReadSource(OS_TEXT("src/ecs/systems/render/streaming/ModelStreamingSystem.cpp"), system_impl)
     || !ReadSource(OS_TEXT("inc/hgl/ecs/support/assembly/ModelAssemblyStage.h"), assembly_header)
     || !ReadSource(OS_TEXT("src/ecs/support/assembly/ModelAssemblyStage.cpp"), assembly_impl))
    {
        GLogError(u8"TestModelStreamingRefs: 读取源文件失败");
        return 9;
    }

    TestBorrowHoldsPayload();
    TestIdentityFailsClosed();
    TestNoRegistryNoIdentity();
    TestStructureContract(component_header, system_header, system_impl,
                          assembly_header, assembly_impl);
    TestProviderContract(assembly_header, assembly_impl, system_impl);

    if (g_failed > 0)
    {
        GLogError(u8"=== TestModelStreamingRefs: %d 项通过，%d 项失败 ===", g_passed, g_failed);

        hgl::io::FileOutputStream *fos = hgl::io::CreateFileOutputStream(
            OS_TEXT("TestModelStreamingRefs.failures.txt"));

        if (fos)
        {
            fos->Write(g_fail_log.c_str(), g_fail_log.Length());
            delete fos;
        }

        return g_phase > 0 ? g_phase : 1;
    }

    GLogInfo(u8"=== TestModelStreamingRefs: %d 项全部通过 ===", g_passed);
    return 0;
}
