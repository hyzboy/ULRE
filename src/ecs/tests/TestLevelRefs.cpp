// TestLevelRefs.cpp —— rh4-level-refs：关卡实例只持几何身份，不跨帧持裸资产指针
//
// 背景（inventory「世界/环境/装配」行 + T1 契约）：
// `LevelLoader::Instantiate()` 把 `geo:` 节点解析出的 `const GeometryAsset*` 存进
// `LevelInstance::RuntimeNode::geometry_asset`。关卡实例**跨帧存活**（装载一次、
// 卸载才释放），而几何资产由 `GeometryAssetRegistry` 按 URI 持有、可能在关卡存续期间
// 被清表或重建 —— 那个裸指针既不能自证有效，也无从核对。
//
// 同时它内部其实**不需要**跨帧：唯一消费者是同一次 `Instantiate()` 里构造
// `PrimitiveAsset`（`PrimitiveAsset` 自己会把资产折成 `geometry_handle`）。
// 因此正确形态与 `rh4-environmMENT-refs` 同理：跨帧记身份，指针只在当次调用内借用。
//
// 本测试钉住的语义：
//   LR-1 契约：装配产物里不再有 `const GeometryAsset *` 成员，改为几何身份；
//   LR-2 契约：装载器当场折身份；无身份记警告但不改变装配结果（旧行为保留）；
//   LR-3 契约：`PrimitiveAsset` 用当次解析出的指针构造，实现里不再经成员取指针；
//   LR-4 行为：几何身份在清表后不可解析（消费方据此 fail-closed）。
//
// 运行：`TestLevelRefs`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/world/assembly/LevelLoader.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/render/contracts/PrimitiveType.h>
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
            GLogError(u8"TestLevelRefs 失败（阶段 %d）: %s", g_phase, what);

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

    // ── LR-1 头文件契约 ──────────────────────────────────────────────────
    void TestHeaderContract(const AnsiString &header)
    {
        g_phase = 1;

        Check(!Contains(header, "const GeometryAsset *geometry_asset")
           && !Contains(header, "hgl::GeometryHandle geometry_handle")
           && !Contains(header, "Geometry *geometry = nullptr"),
              "LR-1 公开头不得暴露几何资产内部装配成员");
    }

    // ── LR-2/LR-3 实现契约 ───────────────────────────────────────────────
    void TestImplementationContract(const AnsiString &impl)
    {
        g_phase = 2;

        Check(!Contains(impl, "runtime->geometry_asset"),
              "LR-2 实现不得再经成员访问几何资产指针");
        Check(Contains(impl, "hgl::GeometryHandle geometry_handle"),
              "LR-1 装配产物必须记录几何资产身份");
        Check(Contains(impl, "Geometry *geometry = nullptr"),
              "LR-1 自建几何仍归本实例所有（presets 路径）");
        Check(Contains(impl, "归本实例所有"),
              "LR-1 必须写清自建几何与引用身份的归属差异");
        Check(Contains(impl, "runtime->geometry_handle = registry->HandleOf(node_geometry_asset)"),
              "LR-2 装载时必须当场把资产折成身份");
        Check(Contains(impl, "if (!runtime->geometry_handle.IsValid())"),
              "LR-2 无身份必须被显式识别");
        Check(Contains(impl, "\"Instantiate: geometry asset has no registry identity"),
              "LR-2 无身份必须留痕（警告），不得静默当有身份用");

        Check(Contains(impl, "GeometryAsset *node_geometry_asset = nullptr"),
              "LR-3 指针必须是当次调用内的局部量");
        Check(Contains(impl, "node_geometry_asset->GetGeometry()"),
              "LR-3 构造 PrimitiveAsset 必须用当次解析结果");
        Check(!Contains(impl, "runtime->primitive = PrimitiveAsset(\n                        runtime->"),
              "LR-3 不得再从成员取指针构造 PrimitiveAsset");
    }

    // ── LR-4 身份在清表后不可解析 ─────────────────────────────────────────
    void TestIdentityFailsClosed()
    {
        g_phase = 3;

        struct FakeGeometry { int tag = 0; };

        using GeoSlotMap = GenerationalSlotMap<GeometryAssetTag, FakeGeometry>;
        using GeoBorrow  = ResourceBorrow<GeometryAssetTag, FakeGeometry>;

        GeoSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        FakeGeometry asset;

        const GeometryHandle handle = map.Acquire(&asset);
        if (!Check(handle.IsValid(), "LR-4 首次登记给出有效身份"))
            return;

        Check(map.PeekForDiagnostics(handle) == &asset, "LR-4 身份解析到登记对象");

        FakeGeometry *handed = nullptr;
        Check(map.ReleaseSlot(handle, handed) == GeoSlotMap::ReleaseResult::Released
                  && handed == &asset,
              "LR-4 释放时交出载荷");

        // 清表后（等价于 registry->Clear）：旧身份必然解析不到，消费方据此 fail-closed。
        Check(!map.IsAlive(handle), "LR-4 清表后旧身份不得报告存活");
        Check(map.PeekForDiagnostics(handle) == nullptr,
              "LR-4 清表后旧身份必须解析为空");

        const GeoBorrow borrow = GeoBorrow::Borrow(map, handle);
        Check(!borrow, "LR-4 清表后借用必须失败（关卡节点应跳过而不是用悬垂指针）");

        // 同址重建：身份换代，旧身份仍不可解析。
        const GeometryHandle rebuilt = map.Acquire(&asset);
        Check(rebuilt.IsValid() && rebuilt != handle, "LR-4 同址重建必须换代");
        Check(map.PeekForDiagnostics(handle) == nullptr,
              "LR-4 旧身份不得命中同址新对象");
        Check(map.PeekForDiagnostics(rebuilt) == &asset,
              "LR-4 新身份解析到重建对象");

        FakeGeometry *handed2 = nullptr;
        map.ReleaseSlot(rebuilt, handed2);
    }
}

int main(int, char **)
{
    AnsiString header;
    AnsiString impl;

    if (!ReadSource(OS_TEXT("inc/hgl/world/assembly/LevelLoader.h"), header)
     || !ReadSource(OS_TEXT("src/WorldAssembly/asset/LevelLoader.cpp"), impl))
    {
        GLogError(u8"TestLevelRefs: 读取 LevelLoader 源文件失败");
        return 9;
    }

    TestHeaderContract(header);
    TestImplementationContract(impl);
    TestIdentityFailsClosed();

    if (g_failed > 0)
    {
        GLogError(u8"=== TestLevelRefs: %d 项通过，%d 项失败 ===", g_passed, g_failed);

        hgl::io::FileOutputStream *fos = hgl::io::CreateFileOutputStream(
            OS_TEXT("TestLevelRefs.failures.txt"));

        if (fos)
        {
            fos->Write(g_fail_log.c_str(), g_fail_log.Length());
            delete fos;
        }

        return g_phase > 0 ? g_phase : 1;
    }

    GLogInfo(u8"=== TestLevelRefs: %d 项全部通过 ===", g_passed);
    return 0;
}
