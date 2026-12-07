// TestTextureRowEvidenceRetire.cpp —— rh7-texture-row-retire：纹理配置行的凭据退休
//
// 背景：`MaterialTextureReferencePool` 原先只有 `Retire(allocation, retire_epoch)`，
// 阈值由调用方按「当前提交数 + 固定宽限」估算（启发式）。本步补上 R5-b 记账三件套：
//   NoteRowReferenced / GetRowTouchSerial / RetireByEvidence
// 阈值改取「该行最后一次被 GPU 引用的已成功提交序号」。
//
// 关键危险点（本测试的核心）：本池的行池**不挂退休闸门**（owner = nullptr 回收域）。
// `ActiveRowPool::ReleaseByEvidence` 在无记账时退化成 `Release(id, UINT64_MAX)`，
// 无闸门即**立即归还行号**（fail-open，GPU 可能仍在读）。故新入口必须自行 fail-closed，
// 且绝不能转调 ReleaseByEvidence —— 源码钉 TR-C5 负向守住这一点。
//
// 钉住：
//   TR-1..TR-12 行为（真实设备）：未记账拒绝、未知序号拒绝、取 max 不回退、
//        受理后延迟、未达阈值不收割、到期收割 + 行号复用 + 分配代推进、
//        陈旧/跨池/零行分配拒绝、重复退休拒绝、到期水位按受理时快照精确生效。
//   TR-C1..TR-C6 契约：池与注册表暴露三件套；fail-closed 分支存在；
//        退休走 ReleaseDeferred 同一回收域；不得出现 ReleaseByEvidence。
//
// 运行：`TestTextureRowEvidenceRetire`（仓库根），退出码 0 = 全部通过。

#include <hgl/graph/module/MaterialTextureReferencePool.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/vk/VKInstance.h>
#include <hgl/vk/VKDeviceCreater.h>
#include <hgl/vk/VKDevice.h>
#include <hgl/vk/VKQueue.h>
#include <hgl/vk/VKSubmissionFaults.h>
#include <hgl/vk/VKSubmissionTracker.h>
#include <hgl/vk/buffer/ActiveRowPool.h>
#include <hgl/platform/Window.h>
#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"

#include <cstdint>
#include <cstring>

namespace
{
    using namespace hgl;
    using namespace hgl::graph;

    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[TR] 失败: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;

        char chunk[4096];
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

    struct Fixture
    {
        Window         *win    = nullptr;
        VulkanInstance *inst   = nullptr;
        VulkanDevice   *device = nullptr;

        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestTextureRowEvidenceRetire"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestTextureRowEvidenceRetire"), validation, &cili);
            if (!inst)
            {
                delete validation;   // CreateInstance 失败时不接管所有权
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            return device != nullptr;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
            {
                RunRawQueueOp(device->GetSubmissionTracker(), device->GetGraphicsQueue(),
                              [this] { return device->WaitIdleResult(); });

                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(),
                      "TR-0 设备关闭必须终态成功（纹理配置行池已全部释放）");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }

            if (validation) validation_errors = validation->TotalErrors();

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }
        }
    };

    /// 两张声明的纹理引用行：行距 16B，容量 4（物理 5 行，行 0 恒为零行）。
    void MakeDefinition(mtl::ResolvedMaterial &definition,
                        mtl::MaterialTextureReferenceLayout &layout,
                        const char *domain)
    {
        definition = mtl::ResolvedMaterial{};
        definition.domain_name = domain;

        layout = mtl::MaterialTextureReferenceLayout{};
        layout.layout_hash = 0x7A5E11u;
        layout.reference_count = 2;
        layout.row_stride =
            layout.reference_count * static_cast<uint32_t>(sizeof(mtl::MaterialTextureReference));
        layout.max_configuration_count = 4;
    }

    void RunBehavior(Fixture &f)
    {
        mtl::ResolvedMaterial definition;
        mtl::MaterialTextureReferenceLayout layout;
        MakeDefinition(definition, layout, "TextureRowEvidence");

        MaterialTextureReferencePool pool;
        if (!Check(pool.Initialize(f.device, definition, layout),
                   "TR-0 真机纹理配置行池必须建立"))
            return;

        MaterialTextureConfigurationAllocation a{};
        if (!Check(pool.Acquire(a), "TR-0 必须能申请一行配置"))
            return;

        mtl::MaterialTextureReference refs[2] = { {7u, 0u}, {9u, 0u} };
        Check(pool.Write(a, refs, 2), "TR-0 整行写入必须成功");
        Check(pool.GetLiveConfigurationCount() == 1, "TR-0 活跃计数必须为 1");

        // TR-1 未记账 ⇒ 触碰序号未知
        Check(pool.GetRowTouchSerial(a) == ActiveRowPool::UnknownTouchSerial,
              "TR-1 未记账行的触碰序号必须是 UnknownTouchSerial");

        // TR-2 fail-closed：无凭据不得受理，更不得立即归还行号
        Check(!pool.RetireByEvidence(a), "TR-2 无记账的凭据退休必须拒绝");
        pool.CollectRetired(UINT64_MAX);
        Check(pool.GetLiveConfigurationCount() == 1,
              "TR-2 拒绝后即便按已静默水位收割，行也必须仍活跃");
        Check(pool.IsValidAllocation(a), "TR-2 拒绝后原分配必须仍有效");

        // TR-3 未知提交序号不得写成「第 0 次提交已静默」
        Check(!pool.NoteRowReferenced(a, ActiveRowPool::UnknownTouchSerial),
              "TR-3 未知提交序号的记账必须拒绝");
        Check(pool.GetRowTouchSerial(a) == ActiveRowPool::UnknownTouchSerial,
              "TR-3 被拒的记账不得留下触碰序号");

        // TR-4 记账取 max，不回退
        Check(pool.NoteRowReferenced(a, 7), "TR-4 有效提交序号记账必须受理");
        Check(pool.GetRowTouchSerial(a) == 7, "TR-4 触碰序号必须等于记账值");
        Check(pool.NoteRowReferenced(a, 5), "TR-4 较低序号记账仍受理（幂等）");
        Check(pool.GetRowTouchSerial(a) == 7, "TR-4 触碰序号只前进不回退");

        // TR-5 受理后进延迟回收域，不立即归还
        Check(pool.RetireByEvidence(a), "TR-5 有凭据的退休必须受理");
        Check(pool.GetLiveConfigurationCount() == 1,
              "TR-5 受理后不得立即归还行号");

        // TR-6 未达触碰水位不得收割，行号不得被复用
        pool.CollectRetired(6);
        Check(pool.GetLiveConfigurationCount() == 1,
              "TR-6 完成水位低于触碰序号时不得收割");

        MaterialTextureConfigurationAllocation b{};
        Check(pool.Acquire(b), "TR-6 未到期时仍应能申请另一行");
        Check(b.row_index != a.row_index, "TR-6 未到期行号不得交给新分配");

        // TR-7 达到水位后收割：行号可复用，分配代推进
        pool.CollectRetired(7);
        Check(pool.GetLiveConfigurationCount() == 1,
              "TR-7 只收割到期行，另一行仍活跃");
        Check(!pool.IsValidAllocation(a), "TR-7 收割后旧分配必须失效");

        MaterialTextureConfigurationAllocation c{};
        Check(pool.Acquire(c), "TR-7 收割后必须能再申请");
        Check(c.row_index == a.row_index, "TR-7 到期行号必须可复用");
        Check(c.allocation_generation != a.allocation_generation,
              "TR-7 行号复用必须推进分配代");
        Check(pool.GetRowTouchSerial(c) == ActiveRowPool::UnknownTouchSerial,
              "TR-7 复用行的历史触碰序号必须清零");

        // TR-8 陈旧分配（旧分配代）一律拒绝
        Check(!pool.NoteRowReferenced(a, 9), "TR-8 陈旧分配记账必须拒绝");
        Check(pool.GetRowTouchSerial(a) == ActiveRowPool::UnknownTouchSerial,
              "TR-8 陈旧分配查询必须返回未知");
        Check(!pool.RetireByEvidence(a), "TR-8 陈旧分配凭据退休必须拒绝");

        // TR-9 重复退休拒绝
        Check(pool.NoteRowReferenced(c, 11), "TR-9 复用行记账必须受理");
        Check(pool.RetireByEvidence(c), "TR-9 复用行凭据退休必须受理");
        Check(!pool.RetireByEvidence(c), "TR-9 重复凭据退休必须拒绝");

        // TR-10 到期水位在受理时快照：受理后抬高记账不改写已排定的阈值
        Check(pool.NoteRowReferenced(c, 20), "TR-10 延迟回收中的行仍接受更高记账");
        pool.CollectRetired(10);
        Check(pool.GetRowTouchSerial(c) == 20,
              "TR-10 完成水位低于受理时快照不得收割");
        Check(pool.GetLiveConfigurationCount() == 2,
              "TR-10 未到期的行仍须计入活跃");
        pool.CollectRetired(11);
        Check(pool.GetRowTouchSerial(c) == ActiveRowPool::UnknownTouchSerial,
              "TR-10 达到受理时快照水位必须收割并清零触碰");
        Check(pool.GetLiveConfigurationCount() == 1,
              "TR-10 收割后活跃数必须下降");

        // TR-11 跨池分配拒绝
        mtl::ResolvedMaterial other_definition;
        mtl::MaterialTextureReferenceLayout other_layout;
        MakeDefinition(other_definition, other_layout, "TextureRowEvidenceOther");

        MaterialTextureReferencePool other_pool;
        if (Check(other_pool.Initialize(f.device, other_definition, other_layout),
                  "TR-11 第二个域的行池必须建立"))
        {
            MaterialTextureConfigurationAllocation other{};
            if (Check(other_pool.Acquire(other), "TR-11 第二个池必须能申请行"))
            {
                Check(!pool.NoteRowReferenced(other, 30),
                      "TR-11 跨池记账必须拒绝");
                Check(pool.GetRowTouchSerial(other) == ActiveRowPool::UnknownTouchSerial,
                      "TR-11 跨池查询必须返回未知");
                Check(!pool.RetireByEvidence(other), "TR-11 跨池凭据退休必须拒绝");
                Check(other_pool.NoteRowReferenced(other, 30),
                      "TR-11 本池记账必须受理");
                Check(other_pool.RetireByEvidence(other),
                      "TR-11 本池凭据退休必须受理");
                other_pool.CollectRetired(30);
            }
        }

        // TR-12 预留零行不得被凭据退休
        MaterialTextureConfigurationAllocation zero = b;
        zero.row_index = 0;
        Check(!pool.NoteRowReferenced(zero, 40), "TR-12 零行记账必须拒绝");
        Check(!pool.RetireByEvidence(zero), "TR-12 零行凭据退休必须拒绝");

        pool.CollectRetired(UINT64_MAX);
        Check(pool.IsValidAllocation(b), "TR-12 未受理退休的行不得被静默水位收割");
        Check(pool.GetLiveConfigurationCount() == 1,
              "TR-12 静默水位只收割已受理退休的行");
    }

    void RunContract()
    {
        AnsiString pool_h, pool_cpp, reg_h, reg_cpp;
        if (!Check(ReadSource(OS_TEXT("inc/hgl/graph/module/MaterialTextureReferencePool.h"), pool_h)
                && ReadSource(OS_TEXT("src/SceneGraph/module/MaterialTextureReferencePool.cpp"), pool_cpp)
                && ReadSource(OS_TEXT("inc/hgl/graph/module/SSBOBufferRegistry.h"), reg_h)
                && ReadSource(OS_TEXT("src/SceneGraph/module/SSBOBufferRegistry.cpp"), reg_cpp),
                   "TR-C0 必须能读到池与注册表源码（cwd = 仓库根）"))
            return;

        Check(pool_h.Contains("bool NoteRowReferenced(")
           && pool_h.Contains("uint64_t GetRowTouchSerial(")
           && pool_h.Contains("bool RetireByEvidence("),
              "TR-C1 池必须暴露记账/查询/凭据退休三件套");

        Check(SegmentContains(pool_cpp,
                              "bool MaterialTextureReferencePool::RetireByEvidence(", "\n}",
                              "ActiveRowPool::UnknownTouchSerial")
           && SegmentContains(pool_cpp,
                              "bool MaterialTextureReferencePool::RetireByEvidence(", "\n}",
                              "return false;"),
              "TR-C2 无记账必须 fail-closed 拒绝");

        Check(SegmentContains(pool_cpp,
                              "bool MaterialTextureReferencePool::RetireByEvidence(", "\n}",
                              "row_pool.ReleaseDeferred(allocation.row_index, touch_serial)"),
              "TR-C3 凭据退休阈值取触碰序号并进 ReleaseDeferred 回收域");

        Check(SegmentContains(pool_cpp,
                              "bool MaterialTextureReferencePool::RetireByEvidence(", "\n}",
                              "row_pool.IsPendingRelease(allocation.row_index)"),
              "TR-C4 已在延迟回收中的行不得重复受理");

        Check(!pool_cpp.Contains("ReleaseByEvidence("),
              "TR-C5 本池无退休闸门，不得转调会 fail-open 的 ReleaseByEvidence");

        Check(reg_h.Contains("bool NoteMaterialTextureConfigurationReferenced(")
           && reg_h.Contains("uint64_t GetMaterialTextureConfigurationTouchSerial(")
           && reg_h.Contains("bool RetireMaterialTextureConfigurationByEvidence("),
              "TR-C6 注册表必须转发三件套");

        Check(SegmentContains(reg_cpp,
                              "bool SSBOBufferRegistry::NoteMaterialTextureConfigurationReferenced(", "\n}",
                              "pool && pool->NoteRowReferenced(allocation, submit_serial)")
           && SegmentContains(reg_cpp,
                              "bool SSBOBufferRegistry::RetireMaterialTextureConfigurationByEvidence(", "\n}",
                              "!pool || !pool->RetireByEvidence(allocation)"),
              "TR-C7 注册表转发必须保留池不存在时的拒绝语义");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextureRowEvidenceRetire"));

    RunContract();

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        f.Teardown();
        return g_failed == 0 ? 0 : 1;
    }

    RunBehavior(f);

    f.Teardown();

    Check(f.validation_errors == 0u,
          "TR-0 验证层全程（含关闭路径）不得报任何错误");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestTextureRowEvidenceRetire: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestTextureRowEvidenceRetire: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
