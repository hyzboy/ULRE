// TestResourceResidency.cpp —— B06：CPU/GPU 驻留与内容版本正交契约
//
// 冻结以下结论：
//   P1 CPU 内容丢弃必须可重建或显式可丢弃；否则拒绝且状态不变；
//   P2 GPU 卸载在镜像可信或源可重建时无损；GPU 写入后镜像过期需显式 allow_lossy；
//   P3 版本 0 不得冒充有效内容；GPU 卸载后载荷版本必须归零；
//   P4 非法迁移一律不改变描述（先判断后修改）；
//   P5 CPU 与 GPU 状态可以正交组合（MetaOnly + GPU Resident 合法）；
//   P6 能力与来源必须同时成立，声明 NotRebuildable 时即使有源也不得重建。

#include <hgl/core/ResourceResidency.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceResidency 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    ResourceResidencyDesc Rebuildable()
    {
        ResourceResidencyDesc desc;
        desc.rebuild        = RebuildCapability::FromSource;
        desc.has_source     = true;
        desc.source_version = 7;
        return desc;
    }

    ResourceResidencyDesc ResidentCpu(const uint64 version)
    {
        ResourceResidencyDesc desc = Rebuildable();
        desc.source_version = version;
        Check(BeginCpuLoad(desc) == ResidencyOutcome::Ok, "前置：CPU 加载必须可开始");
        Check(CompleteCpuLoad(desc, version) == ResidencyOutcome::Ok, "前置：CPU 加载必须可完成");
        return desc;
    }

    ResourceResidencyDesc ResidentGpu(const uint64 version)
    {
        ResourceResidencyDesc desc = ResidentCpu(version);
        Check(BeginGpuUpload(desc) == ResidencyOutcome::Ok, "前置：GPU 上传必须可开始");
        Check(CompleteGpuUpload(desc, version) == ResidencyOutcome::Ok, "前置：GPU 上传必须可完成");
        return desc;
    }

    bool SameDesc(const ResourceResidencyDesc &a, const ResourceResidencyDesc &b)
    {
        return a.cpu == b.cpu && a.gpu == b.gpu && a.rebuild == b.rebuild &&
               a.has_source == b.has_source && a.source_version == b.source_version &&
               a.mirror_valid == b.mirror_valid &&
               a.cpu_mirror_version == b.cpu_mirror_version &&
               a.gpu_payload_version == b.gpu_payload_version &&
               a.gpu_contents_dirty == b.gpu_contents_dirty &&
               a.upload_input == b.upload_input &&
               a.upload_input_version == b.upload_input_version;
    }

    // ── P1：CPU 丢弃的可重建判定 ────────────────────────────────────────
    void TestCpuUnloadRequiresRebuild()
    {
        ResourceResidencyDesc no_source;
        no_source.rebuild = RebuildCapability::NotRebuildable;
        Check(BeginCpuLoad(no_source) == ResidencyOutcome::Ok, "P1 前置：加载必须开始");
        Check(CompleteCpuLoad(no_source, 3) == ResidencyOutcome::Ok, "P1 前置：加载必须完成");

        const ResourceResidencyDesc before = no_source;
        Check(BeginCpuUnload(no_source) == ResidencyOutcome::Irrecoverable,
              "P1 不可重建必须拒绝丢弃 CPU 内容");
        Check(SameDesc(before, no_source), "P1 拒绝不得改变描述");
        Check(no_source.cpu == CpuResidency::Resident, "P1 拒绝后必须仍是 Resident");

        ResourceResidencyDesc rebuildable = ResidentCpu(5);
        Check(BeginCpuUnload(rebuildable) == ResidencyOutcome::Ok, "P1 可重建必须允许丢弃");
        Check(rebuildable.cpu == CpuResidency::Unloading, "P1 必须进入 Unloading");
        Check(CompleteCpuUnload(rebuildable) == ResidencyOutcome::Ok, "P1 丢弃必须可完成");
        Check(rebuildable.cpu == CpuResidency::MetaOnly, "P1 完成后必须为 MetaOnly");
        Check(!rebuildable.mirror_valid && rebuildable.cpu_mirror_version == 0,
              "P1 丢弃后不得残留镜像有效性");

        ResourceResidencyDesc discardable;
        discardable.rebuild = RebuildCapability::Discardable;
        Check(BeginCpuLoad(discardable) == ResidencyOutcome::Ok, "P1 前置：加载必须开始");
        Check(CompleteCpuLoad(discardable, 9) == ResidencyOutcome::Ok, "P1 前置：加载必须完成");
        Check(BeginCpuUnload(discardable) == ResidencyOutcome::Ok,
              "P1 显式 Discardable 必须允许丢弃");
    }

    // ── P2/P3：GPU 卸载的无损判定与版本 ─────────────────────────────────
    void TestGpuEvictRules()
    {
        ResourceResidencyDesc gpu = ResidentGpu(11);
        Check(gpu.gpu_payload_version == 11, "P3 GPU 完成必须记录载荷版本");

        Check(BeginGpuEvict(gpu) == ResidencyOutcome::Ok, "P2 镜像有效时必须可无损卸载");
        Check(CompleteGpuEvict(gpu) == ResidencyOutcome::Ok, "P2 卸载必须可完成");
        Check(gpu.gpu == GpuResidency::Absent, "P2 卸载后必须为 Absent");
        Check(gpu.gpu_payload_version == 0, "P3 卸载后载荷版本必须归零");
        Check(gpu.cpu == CpuResidency::Resident, "P2 GPU 卸载不得影响 CPU 驻留");

        // GPU 写入后镜像过期：无源 ⇒ 拒绝无损卸载。
        ResourceResidencyDesc dirty;
        dirty.rebuild = RebuildCapability::NotRebuildable;
        Check(BeginCpuLoad(dirty) == ResidencyOutcome::Ok, "P2 前置：加载必须开始");
        Check(CompleteCpuLoad(dirty, 1) == ResidencyOutcome::Ok, "P2 前置：加载必须完成");
        Check(BeginGpuUpload(dirty) == ResidencyOutcome::Ok, "P2 前置：上传必须开始");
        Check(CompleteGpuUpload(dirty, 1) == ResidencyOutcome::Ok, "P2 前置：上传必须完成");
        Check(MarkGpuContentsDirty(dirty) == ResidencyOutcome::Ok, "P2 GPU 写入必须可标记");

        const ResourceResidencyDesc before = dirty;
        Check(BeginGpuEvict(dirty) == ResidencyOutcome::WouldLoseData,
              "P2 GPU 内容更新后不得无损卸载");
        Check(SameDesc(before, dirty), "P2 拒绝不得改变描述");

        Check(BeginGpuEvict(dirty, true) == ResidencyOutcome::Ok,
              "P2 显式 allow_lossy 后必须允许卸载");
        Check(CompleteGpuEvict(dirty) == ResidencyOutcome::Ok, "P2 有损卸载必须可完成");
        Check(!dirty.gpu_contents_dirty, "P3 卸载完成后必须清除脏标记");

        // GPU 写入后的内容不能由旧来源证明可重建。
        ResourceResidencyDesc rebuildable = ResidentGpu(2);
        Check(MarkGpuContentsDirty(rebuildable) == ResidencyOutcome::Ok, "P2 前置：必须可标脏");
        Check(BeginGpuEvict(rebuildable) == ResidencyOutcome::WouldLoseData,
              "P2 有源也不得丢弃未证明能恢复的 GPU 写入");
    }

    void TestMismatchedVersions()
    {
        ResourceResidencyDesc cpu = ResidentCpu(5);
        cpu.source_version = 4;
        const ResourceResidencyDesc cpu_before = cpu;
        Check(BeginCpuUnload(cpu) == ResidencyOutcome::Irrecoverable,
              "旧源不能无损恢复较新的 CPU 内容");
        Check(SameDesc(cpu_before, cpu), "拒绝 CPU 卸载不得改变状态");

        ResourceResidencyDesc gpu = ResidentGpu(5);
        gpu.source_version = 4;
        gpu.cpu_mirror_version = 4;
        const ResourceResidencyDesc gpu_before = gpu;
        Check(BeginGpuEvict(gpu) == ResidencyOutcome::WouldLoseData,
              "旧源和旧镜像不能无损恢复 GPU 内容");
        Check(SameDesc(gpu_before, gpu), "拒绝 GPU 卸载不得改变状态");

        ResourceResidencyDesc reload = ResidentGpu(5);
        Check(MarkGpuContentsDirty(reload) == ResidencyOutcome::Ok, "前置：GPU 写入");
        Check(BeginCpuUnload(reload) == ResidencyOutcome::Ok, "前置：丢弃旧 CPU 镜像");
        Check(CompleteCpuUnload(reload) == ResidencyOutcome::Ok, "前置：完成丢弃");
        Check(BeginCpuLoad(reload) == ResidencyOutcome::Ok, "前置：重新加载 CPU 内容");
        Check(CompleteCpuLoad(reload, 5) == ResidencyOutcome::Ok, "前置：完成 CPU 加载");
        Check(BeginGpuEvict(reload) == ResidencyOutcome::WouldLoseData,
              "重新加载旧 CPU 内容不能清除 GPU 写入证据");

        ResourceResidencyDesc upload = ResidentCpu(8);
        Check(BeginGpuUpload(upload) == ResidencyOutcome::Ok, "前置：开始上传");
        const ResourceResidencyDesc uploading = upload;
        Check(CompleteGpuUpload(upload, 9) == ResidencyOutcome::Illegal,
              "上传版本必须匹配有效输入");
        Check(SameDesc(uploading, upload), "上传版本不匹配不得改变状态");
        Check(CompleteGpuUpload(upload, 8) == ResidencyOutcome::Ok,
              "匹配有效镜像的上传必须可完成");

        ResourceResidencyDesc invalid = ResidentCpu(8);
        invalid.rebuild = RebuildCapability::NotRebuildable;
        Check(InvalidateCpuMirror(invalid) == ResidencyOutcome::Ok, "前置：镜像失效");
        const ResourceResidencyDesc invalid_before = invalid;
        Check(BeginGpuUpload(invalid) == ResidencyOutcome::Irrecoverable,
              "无有效镜像或来源时不得上传");
        Check(SameDesc(invalid_before, invalid), "拒绝上传不得改变状态");

        ResourceResidencyDesc source = Rebuildable();
        Check(BeginGpuUpload(source) == ResidencyOutcome::Ok, "有效来源可开始上传");
        Check(CompleteGpuUpload(source, 7) == ResidencyOutcome::Ok,
              "匹配重建源的上传必须可完成");
    }

    void TestUploadInputIsPinned()
    {
        ResourceResidencyDesc pinned = ResidentCpu(8);
        Check(BeginGpuUpload(pinned) == ResidencyOutcome::Ok, "前置：镜像上传在途");
        const ResourceResidencyDesc pinned_before = pinned;
        Check(BeginCpuUnload(pinned) == ResidencyOutcome::Illegal &&
              SameDesc(pinned_before, pinned),
              "镜像上传在途不得卸载其 CPU 输入");
        Check(FailGpuUpload(pinned) == ResidencyOutcome::Ok &&
              BeginCpuUnload(pinned) == ResidencyOutcome::Ok,
              "上传失败后可重新判断 CPU 卸载");

        ResourceResidencyDesc mirror = ResidentCpu(8);
        mirror.source_version = 7;
        Check(BeginGpuUpload(mirror) == ResidencyOutcome::Ok, "前置：从 CPU 镜像开始上传");
        mirror.cpu_mirror_version = 9;
        const ResourceResidencyDesc changed = mirror;
        Check(CompleteGpuUpload(mirror, 9) == ResidencyOutcome::Illegal &&
              SameDesc(changed, mirror),
              "上传过程中出现的新镜像不能冒充已上传输入");
        Check(CompleteGpuUpload(mirror, 7) == ResidencyOutcome::Illegal &&
              SameDesc(changed, mirror),
              "未选择的旧源不能冒充已上传输入");
        Check(FailGpuUpload(mirror) == ResidencyOutcome::Ok, "变化后的上传应可显式失败");
        Check(BeginGpuUpload(mirror) == ResidencyOutcome::Ok &&
              CompleteGpuUpload(mirror, 9) == ResidencyOutcome::Ok,
              "重新开始的上传可使用新镜像");

        ResourceResidencyDesc source = Rebuildable();
        Check(BeginGpuUpload(source) == ResidencyOutcome::Ok, "前置：从源开始上传");
        source.source_version = 8;
        Check(BeginCpuLoad(source) == ResidencyOutcome::Ok &&
              CompleteCpuLoad(source, 7) == ResidencyOutcome::Ok,
              "前置：上传后出现相同版本的 CPU 镜像");
        const ResourceResidencyDesc changed_source = source;
        Check(CompleteGpuUpload(source, 8) == ResidencyOutcome::Illegal &&
              CompleteGpuUpload(source, 7) == ResidencyOutcome::Illegal &&
              SameDesc(changed_source, source),
              "源变化或新出现的镜像不能证明原始源上传完成");
        Check(FailGpuUpload(source) == ResidencyOutcome::Ok, "失效输入应可显式失败");
    }

    // ── P4：非法迁移不改状态 ────────────────────────────────────────────
    void TestIllegalTransitionsAreInert()
    {
        ResourceResidencyDesc desc;
        const ResourceResidencyDesc before = desc;

        Check(CompleteCpuLoad(desc, 1) == ResidencyOutcome::Illegal, "P4 未开始加载不得完成");
        Check(CompleteGpuUpload(desc, 1) == ResidencyOutcome::Illegal, "P4 未开始上传不得完成");
        Check(CompleteGpuEvict(desc) == ResidencyOutcome::Illegal, "P4 未开始卸载不得完成");
        Check(MarkGpuContentsDirty(desc) == ResidencyOutcome::Illegal, "P4 无 GPU 载荷不得标脏");
        Check(BeginGpuEvict(desc) == ResidencyOutcome::Illegal, "P4 无 GPU 载荷不得卸载");
        Check(SameDesc(before, desc), "P4 所有非法迁移都必须不改变描述");

        Check(BeginCpuLoad(desc) == ResidencyOutcome::Ok, "P4 前置：加载必须可开始");
        const ResourceResidencyDesc loading = desc;
        Check(CompleteCpuLoad(desc, 0) == ResidencyOutcome::Illegal, "P3 版本 0 不得冒充内容");
        Check(SameDesc(loading, desc), "P3 版本 0 拒绝不得改变描述");
        Check(CompleteCpuLoad(desc, 4) == ResidencyOutcome::Ok, "P4 合法完成后必须成功");

        Check(BeginCpuLoad(desc) == ResidencyOutcome::Illegal, "P4 已 Resident 不得重复加载");
        Check(FailCpuLoad(desc) == ResidencyOutcome::Illegal, "P4 非 Loading 不得标失败");
    }

    // ── P5：正交组合 ───────────────────────────────────────────────────
    void TestOrthogonalDimensions()
    {
        ResourceResidencyDesc desc = ResidentGpu(5);
        Check(BeginCpuUnload(desc) == ResidencyOutcome::Ok, "P5 前置：CPU 丢弃必须可开始");
        Check(CompleteCpuUnload(desc) == ResidencyOutcome::Ok, "P5 前置：CPU 丢弃必须可完成");

        Check(desc.cpu == CpuResidency::MetaOnly && desc.gpu == GpuResidency::Resident,
              "P5 MetaOnly 与 GPU Resident 必须可同时成立");

        // GPU 仍驻留，指针/内容不受 CPU 卸载影响；再次上传则非法。
        Check(BeginGpuUpload(desc) == ResidencyOutcome::Illegal, "P5 已有 GPU 载荷不得重复上传");

        // 有源 ⇒ 仍可无损卸载 GPU。
        Check(BeginGpuEvict(desc) == ResidencyOutcome::Ok, "P5 CPU MetaOnly 时仍可按源卸载 GPU");
        Check(CompleteGpuEvict(desc) == ResidencyOutcome::Ok, "P5 GPU 卸载必须可完成");
        Check(desc.cpu == CpuResidency::MetaOnly && desc.gpu == GpuResidency::Absent,
              "P5 两个维度必须各自保持");

        // 无源 + CPU 只剩元数据 ⇒ 无数据可上传。
        ResourceResidencyDesc empty;
        empty.rebuild = RebuildCapability::NotRebuildable;
        Check(BeginGpuUpload(empty) == ResidencyOutcome::Irrecoverable,
              "P5 无 CPU 内容且不可重建时不得上传");
    }

    // ── P6：能力必须与来源同时声明 ──────────────────────────────────────
    void TestCapabilityIsAuthoritative()
    {
        ResourceResidencyDesc desc;
        desc.rebuild        = RebuildCapability::NotRebuildable;
        desc.has_source     = true;
        desc.source_version = 3;

        Check(!ResidencyHasRebuildSource(desc),
              "P6 声明 NotRebuildable 时不得仅凭 has_source 重建");

        Check(BeginCpuLoad(desc) == ResidencyOutcome::Ok, "P6 前置：加载必须开始");
        Check(CompleteCpuLoad(desc, 3) == ResidencyOutcome::Ok, "P6 前置：加载必须完成");
        Check(BeginCpuUnload(desc) == ResidencyOutcome::Irrecoverable,
              "P6 能力不足时必须拒绝丢弃 CPU 内容");

        ResourceResidencyDesc unknown;
        unknown.rebuild        = RebuildCapability::Unknown;
        unknown.has_source     = true;
        unknown.source_version = 1;

        Check(!ResidencyHasRebuildSource(unknown), "P6 Unknown 能力必须按不可重建处理");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceResidency"));

    TestCapabilityIsAuthoritative();
    TestCpuUnloadRequiresRebuild();
    TestGpuEvictRules();
    TestMismatchedVersions();
    TestUploadInputIsPinned();
    TestIllegalTransitionsAreInert();
    TestOrthogonalDimensions();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceResidency: %d 项失败 / %d 项检查 ===", g_failed, g_failed + g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceResidency: %d 项全部通过 ===", g_passed);
    return 0;
}
