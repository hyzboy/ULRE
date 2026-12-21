/**
 * TestUnpinGateContract —— rh7-unpin-gate：把「无凭据也给出有限阈值」的 fail-open
 * 退休换算统一成 fail-closed，并让材质数据块行不再只能永久 pin。
 *
 * ── 收口前的两个缺口 ────────────────────────────────────────────────────────
 *
 * ① 六个生产站点直接写 `submit_serial + MaterialTextureConfigurationRetireEpochDelay`。
 *    `submit_serial == 0` 表示「至今没有任何一次成功提交」（CPU 台架 / 设备还没起来），
 *    裸加法把它算成 3 —— 一个**有限**阈值。回收水位线一旦从别处推进到 3，仍在被引用的
 *    配置行就会被收走。同域的 `MaterialDataRowRetireEpoch` / `CustomDataRowRetireEpoch`
 *    早就是 `serial > 0 ? serial + Delay : UINT64_MAX`，只有 texture 配置这一路漏了。
 *
 * ② `MaterialDataBlockRegistry::Clear()` 直接 `blocks.Clear()`，句柄析构走租约
 *    `Release()`，`ready_epoch` 恒为 `UINT64_MAX` ⇒ 行永久 pin，池只增不减。
 *    `MaterialDataBlockAsset::RetireRows(serial)` 早就写好了，却没有任何生产调用者。
 *
 * ── 收口形状 ────────────────────────────────────────────────────────────────
 *
 *   帧边界凭据派发 ──token.submit_serial──▶ MaterialDataBlockRegistry
 *                                              │ NoteSubmitSerial（只进不退）
 *                                              ▼
 *                          Clear() 逐块 RetireRows(serial) ──成功──▶ 销毁句柄
 *                                              └──被拒──▶ 摘出 + 计入残留（O1）
 *
 * ── 两类断言 ────────────────────────────────────────────────────────────────
 *
 * UG-1 / UG-2 是**真实行为**：阈值换算是纯函数，注册表的序号簿是纯 CPU 状态，
 *      都能直接实例化验证。
 * UG-3..UG-5 是**源码契约**：六个站点横跨 ECS 支持层与收集系统，材质块行的有界退休
 *      需要真实 `GlobalSSBOBufferRegistry`（`src/ecs/tests` 下没有图形设备，
 *      同 TestProductionRetireWiring 的限制），但「站点是否走统一换算」「Clear 是否
 *      还在直接销毁」「凭据序号是否真的被写进表」在源码层面可判定。
 *
 * 注意：所有源码匹配串必须是纯 ASCII —— 源文件里的中文注释与 MSVC 代码页相关，
 * 拿它当 needle 会随编码环境漂移。
 */

#include <hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include "LifecycleTestAccess.h"
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/module/MaterialTextureReferencePool.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;
    using namespace hgl::scene;

    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestUnpinGateContract 失败: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream opener(path);
        if (!opener || opener->GetSize() <= 0)
            return false;

        char chunk[4096];
        char filtered[4096];
        int64 got;
        while ((got = opener->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
        {
            int f = 0;
            for (int64 i = 0; i < got; ++i) { if (chunk[i] != '\r') filtered[f++] = chunk[i]; }
            if (f > 0) out_text.Strcat(filtered, f);
        }
        return true;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    { return strstr(src.c_str(), needle) != nullptr; }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin) return false;
        const char *end = strstr(begin, end_needle);
        if (!end) return false;
        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    // fail-closed：段落定位失败同样判不通过，绝不把「找不到」当成「不存在」。
    bool SegmentLacks(const AnsiString &src, const char *begin_needle,
                      const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin) return false;
        const char *end = strstr(begin, end_needle);
        if (!end) return false;
        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) == nullptr;
    }

    bool OrderedAfter(const AnsiString &src, const char *anchor,
                      const char *first, const char *second)
    {
        const char *base = strstr(src.c_str(), anchor);
        if (!base) return false;
        const char *p1 = strstr(base, first);
        if (!p1) return false;
        const char *p2 = strstr(base, second);
        if (!p2) return false;
        return p1 < p2;
    }

    // ── UG-1：阈值换算的真实语义（纯函数）────────────────────────────────────
    void TestEpochSemantics()
    {
        Check(UINT64_MAX == MaterialTextureConfigurationRetireEpoch(0ull),
              "无成功提交（serial=0）必须永久 pin，不得退化成有限阈值");
        Check(1ull + MaterialTextureConfigurationRetireEpochDelay
                  == MaterialTextureConfigurationRetireEpoch(1ull),
              "首次成功提交的阈值 = 1 + 固定宽限");
        Check(41ull + MaterialTextureConfigurationRetireEpochDelay
                  == MaterialTextureConfigurationRetireEpoch(41ull),
              "一般序号的阈值 = serial + 固定宽限");
        Check(MaterialTextureConfigurationRetireEpoch(7ull)
                  < MaterialTextureConfigurationRetireEpoch(8ull),
              "阈值必须随提交序号单调前进");

        // 同域三个换算必须逐字同语义：任何一路重新变成裸加法都会在这里露出来。
        Check(MaterialDataRowRetireEpoch(0ull) == MaterialTextureConfigurationRetireEpoch(0ull),
              "材质数据行与纹理配置行的无凭据处置必须一致");
        Check(CustomDataRowRetireEpoch(0ull) == MaterialTextureConfigurationRetireEpoch(0ull),
              "自定义数据行与纹理配置行的无凭据处置必须一致");
        Check(MaterialDataRowRetireEpoch(9ull) > 9ull
                  && MaterialTextureConfigurationRetireEpoch(9ull) > 9ull,
              "有凭据时阈值必须严格晚于当前提交（不能当帧就收）");
    }

    // ── UG-2：注册表凭据序号簿的真实行为（纯 CPU）────────────────────────────
    void TestRegistrySerialBook()
    {
        ::hgl::mtl::MaterialDataBlockRegistry registry;

        Check(0ull == registry.GetRetireSubmitSerial(),
              "新建注册表没有任何凭据，序号必须是 0（换算给永久 pin）");

        registry.NoteSubmitSerial(0ull);
        Check(0ull == registry.GetRetireSubmitSerial(), "写入 0 不得改变状态");

        registry.NoteSubmitSerial(12ull);
        Check(12ull == registry.GetRetireSubmitSerial(), "首次真实凭据必须被记下");

        registry.NoteSubmitSerial(5ull);
        Check(12ull == registry.GetRetireSubmitSerial(),
              "回退的序号必须忽略：抹掉已有凭据会把阈值算小");

        registry.NoteSubmitSerial(0ull);
        Check(12ull == registry.GetRetireSubmitSerial(),
              "无凭据帧不得把已有凭据清零");

        registry.NoteSubmitSerial(30ull);
        Check(30ull == registry.GetRetireSubmitSerial(), "前进的序号必须被接受");
        Check(MaterialDataRowRetireEpoch(registry.GetRetireSubmitSerial()) > 30ull,
              "记下的序号换算出的阈值必须晚于该次提交");

        // 空表在两种闸门状态下都必须安全，且不产生残留。
        ::hgl::mtl::MaterialDataBlockRegistryTestAccess::Clear(registry);
        Check(0 == registry.GetRetainedCount(), "退休位关闭时空表不得计入残留");
        registry.SetGPURetireOpen(true);
        ::hgl::mtl::MaterialDataBlockRegistryTestAccess::Clear(registry);
        Check(0 == registry.GetRetainedCount(), "退休位开启时空表不得计入残留");
        Check(0 == registry.GetCount(), "空表清空后仍为空");
        Check(30ull == registry.GetRetireSubmitSerial(),
              "Clear 不得抹掉凭据序号（同一注册表可再次装载）");
    }

    // ── UG-3：六个生产站点必须走统一换算，不得留裸加法 ────────────────────────
    void TestThresholdCallSites(const AnsiString &runtime_src, const AnsiString &builder_src,
                                const AnsiString &table_src, const AnsiString &text_src,
                                const AnsiString &collect_src)
    {
        const char *helper = "MaterialTextureConfigurationRetireEpoch(";
        const char *bare_qualified = "+ scene::MaterialTextureConfigurationRetireEpochDelay";
        const char *bare_plain = "+ MaterialTextureConfigurationRetireEpochDelay";

        Check(ContainsToken(runtime_src, helper),
              "MaterialRuntimeTable 的配置行退休必须走统一换算");
        Check(ContainsToken(builder_src, helper),
              "ModelTemplateBuilder 的模板注销必须走统一换算");
        Check(ContainsToken(table_src, helper),
              "ModelTemplateMaterialTable 的模板注销必须走统一换算");
        Check(ContainsToken(text_src, helper),
              "TextRenderPipeline 的配置行退休必须走统一换算");
        Check(ContainsToken(collect_src, helper),
              "RenderCollect_Materialize 的配置行退休必须走统一换算");

        Check(!ContainsToken(runtime_src, bare_qualified) && !ContainsToken(runtime_src, bare_plain),
              "MaterialRuntimeTable 不得留裸加法（serial=0 时会算出有限阈值）");
        Check(!ContainsToken(builder_src, bare_qualified) && !ContainsToken(builder_src, bare_plain),
              "ModelTemplateBuilder 不得留裸加法");
        Check(!ContainsToken(table_src, bare_qualified) && !ContainsToken(table_src, bare_plain),
              "ModelTemplateMaterialTable 不得留裸加法");
        Check(!ContainsToken(text_src, bare_qualified) && !ContainsToken(text_src, bare_plain),
              "TextRenderPipeline 不得留裸加法");
        Check(!ContainsToken(collect_src, bare_qualified) && !ContainsToken(collect_src, bare_plain),
              "RenderCollect_Materialize 不得留裸加法");

        // 换算的输入必须仍是「已成功提交数」，不得被换成帧计数或别的时钟。
        Check(ContainsToken(runtime_src, "render_data->GetGraphicsSubmitSerial()"),
              "MaterialRuntimeTable 的换算输入必须是图形提交序号");
        Check(ContainsToken(builder_src, "context->RenderData().GetGraphicsSubmitSerial()"),
              "ModelTemplateBuilder 的换算输入必须是图形提交序号");
        Check(ContainsToken(table_src, "render_data->GetGraphicsSubmitSerial()"),
              "ModelTemplateMaterialTable 的换算输入必须是图形提交序号");
        Check(ContainsToken(collect_src, "world->Environment().GetGraphicsSubmitSerial()"),
              "RenderCollect_Materialize 的换算输入必须是图形提交序号");

        // 换算 helper 自身必须 fail-closed，且与同域写法一致。
        Check(SegmentContains(collect_src, "const uint64_t retire_epoch =",
                              "RetireMaterialTextureConfiguration(", helper),
              "收集系统的阈值必须先换算再传给退休入口");
    }

    // ── UG-4：材质数据块行解除永久 pin 的接线 ─────────────────────────────────
    void TestMaterialRowUnpin(const AnsiString &registry_hdr, const AnsiString &asset_src,
                              const AnsiString &ctx_src)
    {
        const char *B_CLEAR = "bool Clear()";
        const char *E_CLEAR = "int GetRetainedCount() const";

        Check(ContainsToken(registry_hdr, "uint64_t retire_submit_serial = 0;"),
              "注册表必须持有凭据序号，初值 0（无凭据 ⇒ 永久 pin，与未接线同行为）");
        Check(ContainsToken(registry_hdr, "void NoteSubmitSerial(const uint64_t submit_serial)"),
              "注册表必须提供凭据序号写入入口");
        Check(SegmentContains(registry_hdr, "void NoteSubmitSerial(",
                              "uint64_t GetRetireSubmitSerial() const",
                              "if(submit_serial > retire_submit_serial)"),
              "序号写入必须只进不退（回退与 0 都不得覆盖已有凭据）");

        Check(SegmentContains(registry_hdr, B_CLEAR, E_CLEAR,
                              "asset->RetireRows(retire_submit_serial)"),
              "Clear 必须逐块按凭据阈值有界退休，而不是让析构走永久 pin");
        Check(SegmentLacks(registry_hdr, B_CLEAR, E_CLEAR, "blocks.Clear();"),
              "Clear 不得再整表直接销毁（那等于把行永久 pin 住）");
        // c42：Clear 不再用 DeleteAt，改为「摘所有权 → 销毁」；销毁本身仍是硬要求。
        Check(SegmentContains(registry_hdr, B_CLEAR, E_CLEAR,
                              "delete (handed_back ? handed_back : asset);"),
              "有界退休成功的块必须真正销毁");
        Check(OrderedAfter(registry_hdr, B_CLEAR,
                           "blocks.DetachByValue(detached);",
                           "delete (handed_back ? handed_back : asset);"),
              "销毁必须晚于摘除所有权（否则双份释放）");
        Check(SegmentContains(registry_hdr, B_CLEAR, E_CLEAR, "blocks.DetachAt(i);"),
              "有界退休被拒的块必须摘出保活（O1=leak_and_report）");
        Check(SegmentContains(registry_hdr, B_CLEAR, E_CLEAR, "++retained_block_count;"),
              "保活的块必须计入残留，供关闭报告上报");
        Check(SegmentContains(registry_hdr, B_CLEAR, E_CLEAR,
                              "for(int i = blocks.GetCount() - 1; i >= 0; --i)"),
              "必须倒序遍历：ManagedArray 摘除会换序，正序会漏掉未处理的块");
        Check(SegmentContains(registry_hdr, B_CLEAR, E_CLEAR,
                              "if(!RetireAllowed(\"MaterialDataBlockRegistry::Clear\"))"),
              "退休位关闭时仍必须整表保活，不得销毁任何句柄");

        // 被调用方语义不得被顺手改动：被拒时保留租约，不做证据回退（那会掩盖拒绝）。
        Check(SegmentContains(asset_src, "bool MaterialDataBlockAsset::RetireRows(",
                              "bool MaterialDataBlockAsset::Upload(",
                              "row_lease.RetireBounded(scene::MaterialDataRowRetireEpoch(submit_serial))"),
              "RetireRows 必须用材质数据行的统一换算");
        Check(SegmentLacks(asset_src, "bool MaterialDataBlockAsset::RetireRows(",
                           "bool MaterialDataBlockAsset::Upload(", "RetireByEvidence()"),
              "RetireRows 被拒时不得偷偷走证据回退（拒绝必须可见）");

        // 凭据序号的唯一来源：帧边界的有效提交凭据。
        const char *B_DISP = "uint32 GraphicsContext::DispatchCredentialRetires(";
        const char *E_DISP = "TextureManager *GraphicsContext::GetTextureManager()";

        Check(SegmentContains(ctx_src, B_DISP, E_DISP,
                              "material_data_block_registry_.NoteSubmitSerial(token.submit_serial);"),
              "凭据派发必须把本帧提交序号写进材质数据块表");
        Check(OrderedAfter(ctx_src, B_DISP, "if (!token.IsValid())",
                           "material_data_block_registry_.NoteSubmitSerial("),
              "无效凭据必须先被挡下，绝不能把未提交的序号写进表");

        // 行在 Clear 里才转为有界退休 ⇒ 关闭序列必须在那之后再收一次行池。
        // R2-b 起 `Clear()` 返回可判定结论（`if (!...Clear())`），锚点不再带分号。
        Check(OrderedAfter(ctx_src, "material_data_block_registry_.Clear()",
                           "material_data_block_registry_.Clear()",
                           "global_ssbo_registry->CollectRetiredRowPools(UINT64_MAX)"),
              "材质块行退休之后必须再收一次行池，否则到期行收不回来");
    }

    // ── UG-5：明确不在本节点接线的入口，必须保持零生产调用者 ──────────────────
    void TestDeferredEntriesStayUnwired(const AnsiString &load_mesh_src,
                                        const AnsiString &block_registry_src,
                                        const AnsiString &runtime_src,
                                        const AnsiString &text_src,
                                        const AnsiString &collect_src)
    {
        // StampRowRangeTouch 的 serial 必须是「该行最后一次被 GPU 用到的提交序号」。
        // GetRowBinding 只在加载期被调用，拿加载期序号去 stamp 会把阈值算小 ⇒ UAF。
        // 每帧行使用集是独立特性，不在本节点范围内。
        Check(!ContainsToken(load_mesh_src, "StampRowRangeTouch"),
              "加载期不得给行区间打触碰记账（会低估阈值）");
        Check(!ContainsToken(block_registry_src, "StampRowRangeTouch"),
              "材质块注册表不得在加载期打触碰记账");

        // 半接的记账入口比不接更危险：只记一部分行会让证据水位偏小。
        Check(!ContainsToken(runtime_src, "NoteMaterialTextureConfigurationReferenced"),
              "MaterialRuntimeTable 不得半接配置行记账");
        Check(!ContainsToken(text_src, "NoteMaterialTextureConfigurationReferenced"),
              "TextRenderPipeline 不得半接配置行记账");
        Check(!ContainsToken(collect_src, "NoteMaterialTextureConfigurationReferenced"),
              "RenderCollect_Materialize 不得半接配置行记账");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestUnpinGateContract"));

    TestEpochSemantics();
    TestRegistrySerialBook();

    AnsiString runtime_src, builder_src, table_src, text_src, collect_src;
    AnsiString registry_hdr, asset_src, ctx_src, load_mesh_src, block_registry_src;

    if (!ReadSource(OS_TEXT("src/ecs/support/material/MaterialRuntimeTable.cpp"), runtime_src)
        || !ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateBuilder.cpp"), builder_src)
        || !ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateMaterialTable.cpp"), table_src)
        || !ReadSource(OS_TEXT("src/ecs/support/text/TextRenderPipeline.cpp"), text_src)
        || !ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollect_Materialize.cpp"), collect_src)
        || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h"), registry_hdr)
        || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/MaterialDataBlockAsset.cpp"), asset_src)
        || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_src)
        || !ReadSource(OS_TEXT("src/Scene/mesh/LoadStaticMesh.cpp"), load_mesh_src)
        || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/MaterialDataBlockRegistry.cpp"), block_registry_src))
    {
        GLogError(u8"TestUnpinGateContract: 源文件必须可读（从仓库根运行本测试）");
        return 1;
    }

    TestThresholdCallSites(runtime_src, builder_src, table_src, text_src, collect_src);
    TestMaterialRowUnpin(registry_hdr, asset_src, ctx_src);
    TestDeferredEntriesStayUnwired(load_mesh_src, block_registry_src, runtime_src, text_src, collect_src);

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestUnpinGateContract: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestUnpinGateContract: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}