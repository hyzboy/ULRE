// TestSamplerOwnership.cpp —— rh4-sampler-refs：采样器注册表的归还与预设语义
//
// 背景（inventory「缓冲/采样器/目标」行）：`SamplerManager` 用
// `AutoIdObjectManager<SamplerID,Sampler>` 持有采样器，`CreateSampler` 成功后登记，
// `Release()` 全量销毁。历史缺口是「重建期间在飞描述符未保活」——属于 bindless
// 槽位侧（rh5-bindless-slots）的持有语义；本节点先收口**采样器自身**的所有权：
//
//   · `Release(Sampler*)` 原为 `rm_samplers.Release(s)`（`zero_clear=false`）：
//     只减引用计数、**从不删除**。归零后实例仍留在表中，`Get(id)` 会把它重新
//     解析出来（已交还却被复活），并且直到模块 `Release()` 才释放——一个
//     `VkSampler` 被永久占住。
//   · `CreateSampler` 在登记失败时直接把已创建的采样器丢掉：既没返回也没释放，
//     泄漏一个 `VkSampler`（且设备侧 `TrackObject` 已登记名字）。
//
// 本测试钉住的语义（无需 GPU / Vulkan 设备）：
//   SM-1 归还即注销：Release 走槽表三态释放，无借用时身份失效与载荷销毁同时成立
//   SM-2 借用语义：借用期内不物理销毁，推迟到最后一个归还者（取代旧的隐式引用计数）
//   SM-3 失败不入表：创建失败直接返回 nullptr，不登记空条目
//   SM-4 登记回滚：Acquire 失败时释放已创建的采样器；追踪下沉到设备侧单点
//   SM-5 预设行为不变：sci 原样透传给设备，本层不注入默认值
//   SM-6 模块释放：准入关闭 + 载荷移交是一次原子操作，三种结论下都要处置载荷
//   SM-7 生产路径：预设采样器经 SamplerManager 创建、bindless 只登记非拥有句柄；
//        且这段注册必须晚于 `module_manager->SetGraphicsContext(this)` —— 
//        SamplerManager 是 GraphModule，取设备的唯一路径是上下文，绑定前建采样器
//        必然失败并让整个 `Initialize()` 返回 false（rh-p1c-device-evidence 修掉的次序）。
//   SM-8 关闭顺序：先摘描述符引用，再销毁采样器
//   SM-9 身份契约：代际化槽表 + 独立资源域 + 显式借用/诊断入口（c22-sampler）
//
// 运行：`TestSamplerOwnership`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>



namespace
{
    using namespace hgl;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;   ///< 当前用例序号
    int g_first_fail = 0;   ///< 首个失败所在阶段：无日志 sink 的环境也能定位

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            if (g_failed == 0)
                g_first_fail = g_phase;

            ++g_failed;
            GLogError(u8"TestSamplerOwnership 失败（阶段 %d）: %s", g_phase, what);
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

    // ── SM-1 归还即注销（c22-sampler：槽表身份取代整数 id） ──────────────
    void TestReleaseDeregisters(const AnsiString &cpp)
    {
        Check(CountOccurrences(cpp, "sampler_slots.ReleaseSlot(handle, payload)") == 1,
              "SM-1 归还走槽表三态释放（单点）");

        Check(SegmentContains(cpp, "bool SamplerManager::Release(::hgl::render::vulkan::Sampler *s)", "\n}",
                              "if (!handle.IsValid())"),
              "SM-1 未登记/已交还的指针直接返回（不越权销毁他人）");

        Check(SegmentContains(cpp, "bool SamplerManager::Release(::hgl::render::vulkan::Sampler *s)", "\n}",
                              "delete payload;"),
              "SM-1 无借用时归还即销毁（身份失效与载荷回收同时成立）");

        Check(!SegmentContains(cpp, "bool SamplerManager::Release(::hgl::render::vulkan::Sampler *s)", "\n}",
                               "AutoIdObjectManager"),
              "SM-1 归还不走无代际的旧注册表");
    }

    // ── SM-2 借用语义（取代旧的隐式引用计数） ────────────────────────────
    void TestKeepsBorrowSemantics(const AnsiString &hdr, const AnsiString &cpp)
    {
        Check(strstr(hdr.c_str(), "using SamplerBorrow = ResourceBorrow<SamplerTag,::hgl::render::vulkan::Sampler>;") != nullptr,
              "SM-2 借用由 ResourceBorrow 表达（不再是自制引用计数）");
        Check(SegmentContains(hdr, "SamplerBorrow BorrowSampler(", "}",
                              "SamplerBorrow::Borrow(sampler_slots, handle)"),
              "SM-2 生产解析入口返回带租约借用");

        Check(SegmentContains(cpp, "bool SamplerManager::Release(::hgl::render::vulkan::Sampler *s)", "\n}",
                              "ReleaseResult::DeferredUses"),
              "SM-2 借用中释放必须推迟到归还");
        Check(!SegmentContains(cpp, "case SamplerSlotMap::ReleaseResult::DeferredUses",
                               "\n        default:",
                               "delete payload;"),
              "SM-2 推迟分支不得销毁仍被借用的载荷");
    }

    // ── SM-3/SM-4 创建失败与登记回滚 ─────────────────────────────────────
    void TestCreateFailureAndRollback(const AnsiString &cpp)
    {
        Check(SegmentContains(cpp, "Sampler *SamplerManager::CreateSampler", "\n}",
                              "if (!dev)"),
              "SM-3 无设备时直接返回，不解引用空设备");

        Check(SegmentContains(cpp, "Sampler *SamplerManager::CreateSampler", "\n}",
                              "if (!sampler)"),
              "SM-3 创建失败直接返回（不入表，可重试）");

        const char *create_at = strstr(cpp.c_str(), "dev->CreateSampler(sci)");
        const char *acquire_at = strstr(cpp.c_str(), "sampler_slots.Acquire(sampler)");
        Check(create_at && acquire_at && create_at < acquire_at,
              "SM-3 只在创建成功后才会登记");

        Check(SegmentContains(cpp, "if (!handle.IsValid())", "\n    }", "delete sampler;"),
              "SM-4 登记失败释放已创建的采样器");
        Check(SegmentContains(cpp, "if (!handle.IsValid())", "\n    }", "return nullptr;"),
              "SM-4 登记失败返回空（不返回未持有实例）");

        // 泄漏台账单点：追踪必须在设备侧创建点完成，而不是管理器事后补登。
        Check(!SegmentContains(cpp, "Sampler *SamplerManager::CreateSampler", "\n}",
                               "TrackObject("),
              "SM-4 管理器不得再补登追踪（已下沉到设备侧单点）");
    }

    // ── SM-5 预设行为不变 ────────────────────────────────────────────────
    void TestPresetPassthrough(const AnsiString &cpp)
    {
        const bool passthrough = SegmentContains(
            cpp, "Sampler *SamplerManager::CreateSampler", "\n}",
            "dev->CreateSampler(sci)");
        Check(passthrough, "SM-5 sci 原样透传给设备侧");

        Check(CountOccurrences(cpp, "dev->CreateSampler(") == 1,
              "SM-5 唯一创建调用点");
        Check(!SegmentContains(cpp, "Sampler *SamplerManager::CreateSampler", "\n}",
                               "VkSamplerCreateInfo default"),
              "SM-5 本层不注入默认 create info");
    }

    // ── SM-7 生产路径：SamplerManager 拥有，bindless 只登记句柄 ──────────
    void TestProductionOwnershipPath(const AnsiString &ctx, const AnsiString &bindless_hdr,
                                     const AnsiString &bindless_cpp)
    {
        if (ctx.IsEmpty() || bindless_hdr.IsEmpty() || bindless_cpp.IsEmpty())
        {
            Check(false, "SM-7 读取 GraphicsContext / VKBindlessTextureManager 源文件");
            return;
        }

        // 窗口取「上下文绑定 → 登记关闭贡献者」：预设采样器注册必须落在两者之间。
        // 上界只是把窗口收口在 Initialize() 尾部；下界（绑定）是有语义的：绑定之前
        // `GraphModule::GetDevice()` 必为空，`CreateSampler` 必然失败。
        Check(SegmentContains(ctx, "module_manager->SetGraphicsContext(this);",
                              "device->RegisterCloseContributor(this);",
                              "sampler_manager->CreateSampler("),
              "SM-7 预设采样器经 SamplerManager 创建（拥有权归管理器）");
        Check(SegmentContains(ctx, "module_manager->SetGraphicsContext(this);",
                              "device->RegisterCloseContributor(this);",
                              "RegisterSamplerHandles("),
              "SM-7 bindless 只登记已有句柄，不再自建自毁");
        Check(!SegmentContains(ctx, "module_manager->SetGraphicsContext(this);",
                               "device->RegisterCloseContributor(this);",
                               "RegisterSamplers("),
              "SM-7 预设路径不得再走自建自毁入口");

        // 次序回归防护：bindless 初始化到上下文绑定之间不得再出现采样器创建。
        // 这段区间是历史错位处（先建后绑），一旦回退，Initialize() 会直接返回 false。
        Check(!SegmentContains(ctx, "bindless_texture_manager_->Init(device)",
                               "module_manager->SetGraphicsContext(this);",
                               "sampler_manager->CreateSampler("),
              "SM-7 预设采样器不在上下文绑定之前创建");

        Check(strstr(bindless_hdr.c_str(), "bool RegisterSamplerHandles(") != nullptr,
              "SM-7 暴露非拥有登记入口");
        Check(strstr(bindless_hdr.c_str(), "bool OwnsSamplers()") != nullptr,
              "SM-7 暴露拥有权查询（销毁只对自有句柄）");

        Check(SegmentContains(bindless_cpp, "BindlessTextureManager::RegisterSamplerHandles", "\n}",
                              "samplers_owned_ = false"),
              "SM-7 非拥有登记把拥有权置假（重建时不销毁旧句柄）");
        Check(!SegmentContains(bindless_cpp, "BindlessTextureManager::RegisterSamplerHandles", "\n}",
                               "vkDestroySampler("),
              "SM-7 非拥有登记不得销毁任何句柄");

        Check(SegmentContains(bindless_cpp, "bool BindlessTextureManager::RegisterSamplers", "\n}",
                              "if (samplers_owned_)"),
              "SM-7 自建自毁入口只销毁自己拥有的旧句柄");
        Check(SegmentContains(bindless_cpp, "void BindlessTextureManager::Destroy()", "\n}",
                              "if (samplers_owned_)"),
              "SM-7 销毁时只清理自有句柄（非拥有登记不越权）");
    }

    // ── SM-6 模块释放（准入关闭 + 载荷移交） ─────────────────────────────
    void TestModuleRelease(const AnsiString &hdr, const AnsiString &cpp)
    {
        Check(strstr(hdr.c_str(), "SamplerSlotMap::CloseResult CloseAll(") != nullptr,
              "SM-6 暴露准入关闭入口");
        Check(SegmentContains(cpp, "void SamplerManager::Release()", "\n}",
                              "CloseAll(&blockers)"),
              "SM-6 模块释放走准入关闭（不是逐条 delete）");
        Check(SegmentContains(cpp, "SamplerSlotMap::CloseResult SamplerManager::CloseAll", "\n}",
                              "delete alive[i];"),
              "SM-6 移交载荷逐条销毁（三种结论下都要处置）");
        Check(SegmentContains(cpp, "void SamplerManager::Release()", "}//namespace hgl::scene",
                              "DrainDeferredDestroy();"),
              "SM-6 释放尾段收割已归还的推迟载荷");
        Check(CountOccurrences(cpp, "sampler_slots.TryCloseAndTakeAlive(") == 1,
              "SM-6 关闭与载荷移交必须是一次原子操作（单点）");
    }
    // ── SM-8 关闭顺序：先摘描述符引用，再销毁采样器（rh7-sampler-retire） ──
    // 缺口：Close() 先 SAFE_CLEAR(module_manager)（⇒ SamplerManager 销毁 VkSampler），
    // 再 SAFE_CLEAR(bindless_texture_manager_)。描述符基础设施在被拆之前仍可能引用
    // 已销毁的采样器，违反「描述符引用期间不得销毁采样器」的约束。
    void TestCloseOrderClearsSamplerRefsFirst(const AnsiString &ctx, const AnsiString &bindless_hdr,
                                              const AnsiString &bindless_cpp)
    {
        Check(strstr(bindless_hdr.c_str(), "void ClearSamplerHandles();") != nullptr,
              "SM-8 bindless 暴露「放弃采样器引用」入口");
        Check(SegmentContains(bindless_cpp, "void BindlessTextureManager::ClearSamplerHandles()", "\n}",
                              "samplers_.Clear();"),
              "SM-8 放弃引用只清登记");
        Check(!SegmentContains(bindless_cpp, "void BindlessTextureManager::ClearSamplerHandles()", "\n}",
                               "vkDestroySampler("),
              "SM-8 放弃引用不得销毁任何句柄（销毁权在 SamplerManager）");

        // 顺序契约：ClearSamplerHandles 必须出现在 SAFE_CLEAR(module_manager) 之前。
        Check(SegmentContains(ctx, "ClearSamplerHandles();", "SAFE_CLEAR(module_manager)",
                              "ClearSamplerHandles();"),
              "SM-8 关闭序列先摘描述符引用");
        Check(SegmentContains(ctx, "ClearSamplerHandles();", "SAFE_CLEAR(bindless_texture_manager_)",
                              "ClearSamplerHandles();"),
              "SM-8 摘引用发生在模块销毁与 bindless 销毁之间");
    }
    // ── SM-9 采样器身份契约（c22-sampler）────────────────────────────────
    // 旧实现是无代际的整数 id：交还后 `Get(id)` 仍能解析出同一个「已交还」实例，
    // 重建后又可能在新表里复用旧 id。现在要求：代际化句柄 + 独立域 + 借用入口。
    void TestSamplerIdentityContract(const AnsiString &hdr, const AnsiString &cpp,
                                     const AnsiString &dev_sampler)
    {
        Check(strstr(hdr.c_str(), "using SamplerSlotMap = GenerationalSlotMap<SamplerTag,::hgl::render::vulkan::Sampler>;") != nullptr,
              "SM-9 采样器必须用代际化槽表承载身份");
        Check(!SegmentContains(hdr, "GRAPH_MODULE_CLASS(SamplerManager)", "CreateSampler",
                               "AutoIdObjectManager"),
              "SM-9 不得再用无代际的整数 id 注册表");

        Check(SegmentContains(cpp, "GRAPH_MODULE_CONSTRUCT(SamplerManager)", "\n}",
                              "sampler_slots.BindDomain("),
              "SM-9 必须为采样器分配独立资源域（跨代不静默命中）");
        Check(SegmentContains(cpp, "GRAPH_MODULE_CONSTRUCT(SamplerManager)", "\n}",
                              "ResourceKind::Sampler"),
              "SM-9 域必须声明为采样器类别（跨类别不串号）");

        Check(SegmentContains(hdr, "SamplerHandle HandleOf(", "}",
                              "sampler_slots.FindHandle(s)"),
              "SM-9 必须能按载荷取身份");
        Check(SegmentContains(hdr, "bool IsHandleAlive(", "}",
                              "sampler_slots.IsAlive(handle)"),
              "SM-9 必须能判定身份存活（旧 id 无法回答这一点）");
        Check(SegmentContains(hdr, "Sampler *PeekForDiagnostics(", "}",
                              "sampler_slots.PeekForDiagnostics(handle)"),
              "SM-9 诊断解析必须走显式的无租约入口");

        // 追踪单点：创建与登记必须在同一处，否则绕过管理器的采样器对台账不可见。
        Check(SegmentContains(dev_sampler, "Sampler *Device::CreateSampler", "\n}",
                              "TrackObject(VK_OBJECT_TYPE_SAMPLER"),
              "SM-9 泄漏追踪必须与 vkCreateSampler 同处（唯一登记点）");
        Check(CountOccurrences(dev_sampler, "vkCreateSampler(") == 1,
              "SM-9 设备侧唯一创建点");
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestSamplerOwnership"));

    AnsiString hdr;
    AnsiString cpp;

    if (!ReadSource(OS_TEXT("inc/hgl/scene/module/SamplerManager.h"), hdr)
        || !ReadSource(OS_TEXT("src/Scene/module/SamplerManager.cpp"), cpp))
    {
        GLogError(u8"TestSamplerOwnership: 读取 SamplerManager 源文件失败");
        return 9;
    }

    g_phase = 1; TestReleaseDeregisters(cpp);
    g_phase = 2; TestKeepsBorrowSemantics(hdr, cpp);
    g_phase = 3; TestCreateFailureAndRollback(cpp);
    g_phase = 4; TestPresetPassthrough(cpp);
    g_phase = 5; TestModuleRelease(hdr, cpp);

    AnsiString ctx;
    AnsiString bindless_hdr;
    AnsiString bindless_cpp;

    if (!ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx))
        GLogError(u8"TestSamplerOwnership: 读取 GraphicsContext.cpp 失败");
    if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKBindlessTextureManager.h"), bindless_hdr))
        GLogError(u8"TestSamplerOwnership: 读取 VKBindlessTextureManager.h 失败");
    if (!ReadSource(OS_TEXT("src/Render/Vulkan/VKBindlessTextureManager.cpp"), bindless_cpp))
        GLogError(u8"TestSamplerOwnership: 读取 VKBindlessTextureManager.cpp 失败");

    g_phase = 6; TestProductionOwnershipPath(ctx, bindless_hdr, bindless_cpp);
    g_phase = 7; TestCloseOrderClearsSamplerRefsFirst(ctx, bindless_hdr, bindless_cpp);

    AnsiString dev_sampler;
    if (!ReadSource(OS_TEXT("src/Render/Vulkan/VKDeviceSampler.cpp"), dev_sampler))
        GLogError(u8"TestSamplerOwnership: 读取 VKDeviceSampler.cpp 失败");

    g_phase = 8; TestSamplerIdentityContract(hdr, cpp, dev_sampler);

    if (g_failed == 0)
    {
        GLogInfo(u8"TestSamplerOwnership 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestSamplerOwnership 失败 %d 项（通过 %d 项），首个失败阶段 %d",
              g_failed, g_passed, g_first_fail);
    return g_first_fail;
}
