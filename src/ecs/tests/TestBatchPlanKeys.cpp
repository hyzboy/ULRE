// TestBatchPlanKeys.cpp —— rh4-batches-keys：批键的管线身份与批计划重放校验
//
// 背景（inventory「批次键」行 + 「Graphics/Compute Pipeline」行）：
// `MaterialBatchPlanCache` 按 pass 缓存「程序 → 管线 → 动态状态」的解析结果，
// 稳态帧复用批归属并检查当前管线租约。改造前 `ShaderProgramPipelineKey` 只有裸指针：
//
//   · 管线可经 `RenderPass::ReleasePipeline` 单独释放（rh4-graphics-pipeline 新增），
//     释放后同地址完全可能落一根**新**管线；
//   · 键只做指针字节比较 ⇒ 新旧管线得到**相同的键**，且计划里存的就是旧指针；
//   · 重放路径不重新解析、也不向通道核对 ⇒ 用新管线的指针配旧计划的渲染状态，
//     或直接解引用已析构的对象。这与 rh5-bindless-slots 的 ABA 是同一类缺陷。
//
// 本测试钉住的语义：
//   BK-1 键身份含代际：同指针不同句柄是**不同的键**（判等/有序/哈希三者一致）；
//   BK-2 陈旧判定可观察：句柄失效或槽位被换代复用后，按句柄解析不到原管线；
//   BK-3 严格弱序：任意两键的「小于」互斥，且与判等一致；
//   BK-4 契约：计划缓存的 pass 不再是 `void*`、重放在建批之前逐键核对、
//        生产路径用带 pass 的构造器、拓扑快照折叠管线身份。
//
// 运行：`TestBatchPlanKeys`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/ecs/core/render/ShaderProgramPipelineKey.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl;
    using namespace hgl::ecs;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;

    AnsiString g_fail_log;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestBatchPlanKeys 失败（阶段 %d）: %s", g_phase, what);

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

    /// `needle` 首次出现的字节偏移；未出现返回 -1。
    int IndexOf(const AnsiString &src, const char *needle)
    {
        const char *found = strstr(src.c_str(), needle);
        return found ? static_cast<int>(found - src.c_str()) : -1;
    }

    bool Contains(const AnsiString &src, const char *needle)
    {
        return IndexOf(src, needle) >= 0;
    }

    struct FakePipeline
    {
        int tag = 0;
    };

    using PipelineSlotMap = GenerationalSlotMap<PipelineTag, FakePipeline>;

    ShaderProgramPipelineKey MakeKey(void *pipeline, const PipelineHandle handle)
    {
        // 键只保存指针与身份、不解引用；测试用假对象替身，故意重解释。
        ShaderProgramPipelineKey key(nullptr,
                                     reinterpret_cast<::hgl::render::vulkan::Pipeline *>(pipeline),
                                     ::hgl::mtl::MaterialPipelineConfig{});
        key.pipeline_handle = handle;
        return key;
    }

    // ── BK-1 键身份含代际 ─────────────────────────────────────────────────
    void TestKeyCarriesIdentity()
    {
        g_phase = 1;

        PipelineSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));

        FakePipeline a;
        FakePipeline b;

        const PipelineHandle h_first  = map.Acquire(&a);
        const PipelineHandle h_second = map.Acquire(&b);

        if (!Check(h_first.IsValid() && h_second.IsValid() && h_first != h_second,
                   "BK-1 两个真实身份必须有效且互不相同"))
            return;

        // 同一个管线指针、两个不同身份：就是「同址重建」在键侧的形态。
        ShaderProgramPipelineKey via_first  = MakeKey(&a, h_first);
        ShaderProgramPipelineKey via_second = MakeKey(&a, h_second);

        Check(!(via_first == via_second),
              "BK-1 同指针不同句柄的批键不得判等");
        Check(ShaderProgramPipelineKeyHash()(via_first) != ShaderProgramPipelineKeyHash()(via_second),
              "BK-1 同指针不同句柄的批键哈希必须不同");
        Check(via_first < via_second || via_second < via_first,
              "BK-1 同指针不同句柄的批键必须可分序");

        ShaderProgramPipelineKey same = MakeKey(&a, h_first);
        Check(same == via_first, "BK-1 指针与句柄都相同才是同一个键");
        Check(ShaderProgramPipelineKeyHash()(same) == ShaderProgramPipelineKeyHash()(via_first),
              "BK-1 相等键的哈希必须一致");
        Check(!(same < via_first) && !(via_first < same), "BK-1 相等键互不小于");

        // 无身份（旧路径）沿用改造前语义：指针相同即同键。
        ShaderProgramPipelineKey legacy_a = MakeKey(&b, PipelineHandle());
        ShaderProgramPipelineKey legacy_b = MakeKey(&b, PipelineHandle());
        Check(legacy_a == legacy_b, "BK-1 无句柄的旧路径保持纯指针语义");
    }

    // ── BK-2 陈旧判定可观察（句柄层行为） ────────────────────────────────
    void TestStaleIdentityObservable()
    {
        g_phase = 2;

        PipelineSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));

        FakePipeline first;

        const PipelineHandle h_first = map.Acquire(&first);
        Check(h_first.IsValid(), "BK-2 首次登记给出有效身份");
        Check(map.PeekForDiagnostics(h_first) == &first, "BK-2 身份解析到登记对象");

        FakePipeline *handed = nullptr;
        Check(map.ReleaseSlot(h_first, handed) == PipelineSlotMap::ReleaseResult::Released
                  && handed == &first,
              "BK-2 无借用时释放必须交出载荷");

        // 同址新建：槽位可能被复用，但身份必须换代。
        const PipelineHandle h_rebuilt = map.Acquire(&first);
        Check(h_rebuilt.IsValid() && h_rebuilt != h_first,
              "BK-2 同址重建必须给出不同的身份");
        Check(map.PeekForDiagnostics(h_first) == nullptr,
              "BK-2 旧身份不得解析到同址新对象");
        if (h_rebuilt.Index() == h_first.Index())
            Check(h_rebuilt.Generation() != h_first.Generation(),
                  "BK-2 复用槽位必须换代");

        // 键侧后果：陈旧键不再等于当前键，陈旧键的管线身份解析不出原对象。
        ShaderProgramPipelineKey stale   = MakeKey(&first, h_first);
        ShaderProgramPipelineKey current = MakeKey(&first, h_rebuilt);
        Check(!(stale == current), "BK-2 陈旧键与当前键必须不同");
        Check(map.PeekForDiagnostics(stale.pipeline_handle) != &first,
              "BK-2 陈旧键携带的身份不得解析到当前对象");
        Check(map.PeekForDiagnostics(current.pipeline_handle) == &first,
              "BK-2 当前键携带的身份解析到当前对象");

        FakePipeline *handed2 = nullptr;
        map.ReleaseSlot(h_rebuilt, handed2);
    }

    // ── BK-3 严格弱序 ──────────────────────────────────────────────────────
    void TestStrictWeakOrder()
    {
        g_phase = 3;

        PipelineSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));

        FakePipeline a;
        FakePipeline b;

        const PipelineHandle h1 = map.Acquire(&a);
        const PipelineHandle h2 = map.Acquire(&b);

        ShaderProgramPipelineKey k1 = MakeKey(&a, h1);
        ShaderProgramPipelineKey k2 = MakeKey(&b, h1);
        ShaderProgramPipelineKey k3 = MakeKey(&a, h2);

        const ShaderProgramPipelineKey *keys[3] = { &k1, &k2, &k3 };

        for (int i = 0; i < 3; ++i)
        {
            for (int j = 0; j < 3; ++j)
            {
                const bool lt = *keys[i] < *keys[j];
                const bool gt = *keys[j] < *keys[i];
                const bool eq = *keys[i] == *keys[j];

                if (i == j)
                {
                    Check(!lt && !gt, "BK-3 自我比较既不小于也不大于");
                }
                else if (lt)
                {
                    Check(!gt, "BK-3 两键不得互相小于");
                    Check(!eq, "BK-3 小于关系与判等互斥");
                }
                else if (gt)
                {
                    Check(!eq, "BK-3 大于关系与判等互斥");
                }
                else
                {
                    Check(eq, "BK-3 既不小于也不大于时必须判等");
                }
            }
        }
    }

    // ── BK-4 契约（读源码） ───────────────────────────────────────────────
    void TestContract()
    {
        g_phase = 4;

        AnsiString plan_header;
        AnsiString plan_impl;
        AnsiString build_impl;
        AnsiString pass_header;
        AnsiString key_header;
        AnsiString snapshot_impl;

        const bool ok =
            ReadSource(OS_TEXT("inc/hgl/ecs/support/pipeline/MaterialBatchPlanCache.h"), plan_header)
         && ReadSource(OS_TEXT("src/ecs/support/pipeline/MaterialBatchPlanCache.cpp"), plan_impl)
         && ReadSource(OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"), build_impl)
         && ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKRenderPass.h"), pass_header)
         && ReadSource(OS_TEXT("inc/hgl/ecs/core/render/ShaderProgramPipelineKey.h"), key_header)
         && ReadSource(OS_TEXT("src/ecs/support/storage/MainFrameTopologySnapshot.cpp"), snapshot_impl);

        if (!Check(ok, "BK-4 契约校验所需源文件必须可读"))
            return;

        Check(Contains(plan_header, "const ::hgl::render::vulkan::RenderPass *render_pass"),
              "BK-4 计划槽的 pass 必须是强类型，不得退化为 void*");
        Check(!Contains(plan_header, "const void *render_pass"),
              "BK-4 计划槽不得保留 void* 形式的 pass");
        Check(Contains(plan_header, "::hgl::render::vulkan::RenderPass &render_pass"),
              "BK-4 重放签名必须接收本帧通道");

        const int identity_check = IndexOf(plan_impl, "plan.key.IsCurrent(render_pass, render_pass_manager)");
        const int batch_create   = IndexOf(plan_impl, "new MaterialBatch(key, device, buffer_manager)");

        Check(identity_check >= 0, "BK-4 重放路径必须逐键核对管线身份");
        Check(batch_create >= 0, "BK-4 重放路径必须仍按计划重建批次");
        Check(identity_check >= 0 && batch_create >= 0 && identity_check < batch_create,
              "BK-4 身份核对必须发生在建批之前（否则半成品批次已进批表）");

        const int try_begin = IndexOf(plan_impl, "bool MaterialBatchPlanCache::TryReplay");
        const int reset_on_stale = IndexOf(plan_impl, "Reset();");
        Check(try_begin >= 0 && reset_on_stale > try_begin,
              "BK-4 键陈旧时必须整份计划作废（Reset）");

        Check(Contains(build_impl, "Acquire(current_render_pass)"),
              "BK-4 生产路径按强类型通道取计划槽");
        Check(!Contains(build_impl, "static_cast<const void *>(current_render_pass)"),
              "BK-4 生产路径不得再把通道指针擦成 void*");
        Check(Contains(build_impl, "ShaderProgramPipelineKey key(current_render_pass,"),
              "BK-4 生产路径必须用带通道的构造器填管线身份");
        Check(Contains(build_impl, "TryReplay(cache, *plan_slot, *current_render_pass,"),
              "BK-4 生产路径必须把本帧通道传给重放");

        Check(Contains(pass_header, "bool IsPipelineCurrent(const PipelineHandle handle, const Pipeline *expected)"),
              "BK-4 通道必须提供单点身份判据");
        Check(Contains(pass_header, "return borrow && borrow.Get()==expected;"),
              "BK-4 身份判据必须通过租约核对缓存值");

        Check(Contains(key_header, "pass.IsPipelineCurrent(pipeline_handle, pipeline)"),
              "BK-4 键的主管线必须走同一判据");
        Check(Contains(key_header, "depth_pass->IsPipelineCurrent(depth_prepass_pipeline_handle,"),
              "BK-4 键的深度预通道管线必须向所属通道核对");
        Check(Contains(key_header, "key.pipeline_handle.LowWord()"),
              "BK-4 键哈希必须折叠管线身份");
        Check(Contains(key_header, "pipeline_handle == other.pipeline_handle"),
              "BK-4 键判等必须比较管线身份");

        Check(Contains(snapshot_impl, "batch->key.pipeline_handle.LowWord()"),
              "BK-4 拓扑快照的批身份必须折叠管线身份");
    }
}

int main(int, char **)
{
    TestKeyCarriesIdentity();
    TestStaleIdentityObservable();
    TestStrictWeakOrder();
    TestContract();

    if (g_failed > 0)
    {
        GLogError(u8"=== TestBatchPlanKeys: %d 项通过，%d 项失败 ===", g_passed, g_failed);

        hgl::io::FileOutputStream *fos = hgl::io::CreateFileOutputStream(
            OS_TEXT("TestBatchPlanKeys.failures.txt"));

        if (fos)
        {
            fos->Write(g_fail_log.c_str(), g_fail_log.Length());
            delete fos;
        }

        return g_phase > 0 ? g_phase : 1;
    }

    GLogInfo(u8"=== TestBatchPlanKeys: %d 项全部通过 ===", g_passed);
    return 0;
}
