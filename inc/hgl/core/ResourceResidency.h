#pragma once

/**
 * ResourceResidency —— CPU/GPU 驻留与内容版本的正交契约（阶段 B06）。
 *
 * 为什么不能用一个状态表达：`Alive`（逻辑身份）可以与 `MetaOnly`（CPU 只剩元数据）
 * 和 `Gpu Absent`（没有 GPU 载荷）同时成立；把三者压进一个枚举会让“资源还活着但
 * 暂时没有 GPU 数据”无法表达，也会诱导用“已释放”冒充“可恢复的卸载”。
 *
 * 三个维度：
 *   · 生命周期（`ResourceLifecycle.h` 的 `ResourceState`）：注册、退休、销毁；
 *   · 驻留（本文件）：CPU 与 GPU 各自处于什么状态；
 *   · 内容版本：源版本、CPU 镜像版本、GPU 载荷版本，以及“镜像是否仍可信”。
 *
 * 硬规则：
 *   · **CPU 归零不等于可恢复**：丢弃 CPU 数据必须能由源重建，或显式允许丢弃；
 *     仅有 URI 不构成重建凭据（调用方必须给出 `has_source` 与 `source_version`）。
 *   · **GPU 卸载**：载荷未被 GPU 写入且有效镜像或重建源的版本与载荷一致，才是
 *     无损；否则必须显式 `allow_lossy`，并如实返回 `WouldLoseData`。
 *   · **GPU 写入后 CPU 镜像可能过期**：`MarkGpuContentsDirty` 之后不得再把镜像
 *     当作最新内容。
 *   · 非法迁移一律返回错误且不改变描述；不存在“先改了再失败”的路径。
 *   · 本文件只描述状态与判定，不持有句柄、不分配、不等待 GPU、不读回。
 *
 * 线程契约：状态写入由资源 owner 线程执行；本文件是纯函数，不提供同步。
 *
 * 严禁 STL。
 */

#include <hgl/CoreType.h>

namespace hgl
{
    /// CPU 侧驻留。
    enum class CpuResidency : uint8
    {
        MetaOnly = 0,   ///< 只剩元数据/重建信息；没有可用内容
        Loading,        ///< 正在加载/解析
        Resident,       ///< CPU 内容可用
        Unloading,      ///< 正在丢弃 CPU 内容
        Failed,         ///< 最近一次加载失败
    };

    /// GPU 侧驻留。
    enum class GpuResidency : uint8
    {
        Absent = 0,     ///< 没有 GPU 载荷（不代表资源已销毁）
        Uploading,      ///< 正在创建/上传
        Resident,       ///< GPU 载荷可用
        Evicting,       ///< 正在卸载 GPU 载荷
        Failed,         ///< 最近一次创建/上传失败
    };

    /// 内容的可重建能力（由资源类型/来源声明，不由调用方猜测）。
    enum class RebuildCapability : uint8
    {
        Unknown = 0,      ///< 未声明：一律按不可重建处理
        NotRebuildable,   ///< 没有可用来源，丢弃即不可恢复
        FromSource,       ///< 可由源（文件/生成规约）重建
        Discardable,      ///< 内容允许丢弃（派生/缓存类）
    };

    enum class GpuUploadInput : uint8
    {
        None = 0,
        CpuMirror,
        Source,
    };

    /// 迁移结论。
    enum class ResidencyOutcome : uint8
    {
        Ok = 0,
        Illegal,          ///< 当前状态不允许该迁移（调用方顺序错误）
        Irrecoverable,    ///< 不可重建且无有效镜像：拒绝无损丢弃
        WouldLoseData,    ///< GPU 内容比 CPU 镜像新：拒绝无损卸载
        Unsupported,      ///< 资源类型不声明该能力
    };

    inline const char * GetCpuResidencyName(const CpuResidency state) noexcept
    {
        switch (state)
        {
            case CpuResidency::MetaOnly:  return "MetaOnly";
            case CpuResidency::Loading:   return "Loading";
            case CpuResidency::Resident:  return "Resident";
            case CpuResidency::Unloading: return "Unloading";
            case CpuResidency::Failed:    return "Failed";
        }
        return "Unknown";
    }

    inline const char * GetGpuResidencyName(const GpuResidency state) noexcept
    {
        switch (state)
        {
            case GpuResidency::Absent:    return "Absent";
            case GpuResidency::Uploading: return "Uploading";
            case GpuResidency::Resident:  return "Resident";
            case GpuResidency::Evicting:  return "Evicting";
            case GpuResidency::Failed:    return "Failed";
        }
        return "Unknown";
    }

    inline const char * GetResidencyOutcomeName(const ResidencyOutcome outcome) noexcept
    {
        switch (outcome)
        {
            case ResidencyOutcome::Ok:            return "Ok";
            case ResidencyOutcome::Illegal:       return "Illegal";
            case ResidencyOutcome::Irrecoverable: return "Irrecoverable";
            case ResidencyOutcome::WouldLoseData: return "WouldLoseData";
            case ResidencyOutcome::Unsupported:   return "Unsupported";
        }
        return "Unknown";
    }

    /**
     * 驻留描述（POD）。
     *
     * 版本为 0 表示“未知/不存在”，不能用 0 冒充最新版本。非零版本属于同一
     * 内容版本域，相等表示内容一致；调用方不得给不同内容分配相同版本。
     * `mirror_valid` 与版本分开：有版本号不代表镜像内容完整。
     */
    struct ResourceResidencyDesc
    {
        CpuResidency        cpu    = CpuResidency::MetaOnly;
        GpuResidency        gpu    = GpuResidency::Absent;
        RebuildCapability   rebuild = RebuildCapability::Unknown;

        bool   has_source          = false;  ///< 是否存在可用于重建的来源
        uint64 source_version      = 0;      ///< 0 = 未知

        bool   mirror_valid        = false;  ///< CPU 镜像内容是否完整有效
        uint64 cpu_mirror_version  = 0;      ///< 0 = 无镜像

        uint64 gpu_payload_version = 0;      ///< 0 = 无 GPU 载荷
        bool   gpu_contents_dirty  = false;  ///< GPU 写入后镜像不再代表最新内容
        GpuUploadInput upload_input = GpuUploadInput::None;
        uint64 upload_input_version = 0;
    };

    /// 是否声明了可重建来源（能力与来源必须同时成立）。
    inline bool ResidencyHasRebuildSource(const ResourceResidencyDesc &desc) noexcept
    {
        if (!desc.has_source || desc.source_version == 0)
            return false;

        return desc.rebuild == RebuildCapability::FromSource;
    }

    /// CPU 内容能否被无损丢弃（留下 MetaOnly）。
    inline bool CanDropCpuContents(const ResourceResidencyDesc &desc) noexcept
    {
        if (desc.rebuild == RebuildCapability::Discardable)
            return true;

        return ResidencyHasRebuildSource(desc) && desc.mirror_valid &&
               desc.cpu_mirror_version != 0 &&
               desc.source_version == desc.cpu_mirror_version;
    }

    /// GPU 内容能否被无损卸载（与载荷同版本的 CPU 镜像或源可恢复）。
    inline bool CanEvictGpuLosslessly(const ResourceResidencyDesc &desc) noexcept
    {
        if (desc.gpu_contents_dirty || desc.gpu_payload_version == 0)
            return false;

        if (desc.cpu == CpuResidency::Resident && desc.mirror_valid &&
            desc.cpu_mirror_version == desc.gpu_payload_version)
            return true;

        return ResidencyHasRebuildSource(desc) &&
               desc.source_version == desc.gpu_payload_version;
    }

    // ── CPU 迁移 ────────────────────────────────────────────────────────

    inline ResidencyOutcome BeginCpuLoad(ResourceResidencyDesc &desc) noexcept
    {
        if (desc.cpu != CpuResidency::MetaOnly && desc.cpu != CpuResidency::Failed)
            return ResidencyOutcome::Illegal;

        desc.cpu = CpuResidency::Loading;
        return ResidencyOutcome::Ok;
    }

    inline ResidencyOutcome CompleteCpuLoad(ResourceResidencyDesc &desc,
                                            const uint64 content_version) noexcept
    {
        if (desc.cpu != CpuResidency::Loading)
            return ResidencyOutcome::Illegal;

        if (content_version == 0)
            return ResidencyOutcome::Illegal;   // 0 不得冒充内容版本

        desc.cpu                 = CpuResidency::Resident;
        desc.mirror_valid        = true;
        desc.cpu_mirror_version  = content_version;
        return ResidencyOutcome::Ok;
    }

    inline ResidencyOutcome FailCpuLoad(ResourceResidencyDesc &desc) noexcept
    {
        if (desc.cpu != CpuResidency::Loading)
            return ResidencyOutcome::Illegal;

        desc.cpu          = CpuResidency::Failed;
        desc.mirror_valid = false;
        return ResidencyOutcome::Ok;
    }

    /// 开始丢弃 CPU 内容：不可重建且未声明可丢弃 ⇒ `Irrecoverable`，状态不变。
    inline ResidencyOutcome BeginCpuUnload(ResourceResidencyDesc &desc) noexcept
    {
        if (desc.cpu != CpuResidency::Resident)
            return ResidencyOutcome::Illegal;

        if (desc.gpu == GpuResidency::Uploading && desc.upload_input == GpuUploadInput::CpuMirror)
            return ResidencyOutcome::Illegal;

        if (!CanDropCpuContents(desc))
            return ResidencyOutcome::Irrecoverable;

        desc.cpu = CpuResidency::Unloading;
        return ResidencyOutcome::Ok;
    }

    inline ResidencyOutcome CompleteCpuUnload(ResourceResidencyDesc &desc) noexcept
    {
        if (desc.cpu != CpuResidency::Unloading)
            return ResidencyOutcome::Illegal;

        desc.cpu                = CpuResidency::MetaOnly;
        desc.mirror_valid       = false;
        desc.cpu_mirror_version = 0;
        return ResidencyOutcome::Ok;
    }

    // ── GPU 迁移 ────────────────────────────────────────────────────────

    inline ResidencyOutcome BeginGpuUpload(ResourceResidencyDesc &desc) noexcept
    {
        if (desc.gpu != GpuResidency::Absent && desc.gpu != GpuResidency::Failed)
            return ResidencyOutcome::Illegal;

        const bool valid_mirror = desc.cpu == CpuResidency::Resident &&
                                  desc.mirror_valid && desc.cpu_mirror_version != 0;
        if (!valid_mirror && !ResidencyHasRebuildSource(desc))
            return ResidencyOutcome::Irrecoverable;

        desc.upload_input = valid_mirror ? GpuUploadInput::CpuMirror : GpuUploadInput::Source;
        desc.upload_input_version = valid_mirror ? desc.cpu_mirror_version : desc.source_version;
        desc.gpu = GpuResidency::Uploading;
        return ResidencyOutcome::Ok;
    }

    inline ResidencyOutcome CompleteGpuUpload(ResourceResidencyDesc &desc,
                                              const uint64 payload_version) noexcept
    {
        if (desc.gpu != GpuResidency::Uploading)
            return ResidencyOutcome::Illegal;

        if (payload_version == 0 || payload_version != desc.upload_input_version)
            return ResidencyOutcome::Illegal;

        const bool matching_mirror = desc.upload_input == GpuUploadInput::CpuMirror &&
                                     desc.cpu == CpuResidency::Resident &&
                                     desc.mirror_valid &&
                                     desc.cpu_mirror_version == payload_version;
        const bool matching_source = desc.upload_input == GpuUploadInput::Source &&
                                     ResidencyHasRebuildSource(desc) &&
                                     desc.source_version == payload_version;
        if (!matching_mirror && !matching_source)
            return ResidencyOutcome::Illegal;

        desc.gpu                 = GpuResidency::Resident;
        desc.gpu_payload_version = payload_version;
        desc.gpu_contents_dirty  = false;
        desc.upload_input = GpuUploadInput::None;
        desc.upload_input_version = 0;
        return ResidencyOutcome::Ok;
    }

    inline ResidencyOutcome FailGpuUpload(ResourceResidencyDesc &desc) noexcept
    {
        if (desc.gpu != GpuResidency::Uploading)
            return ResidencyOutcome::Illegal;

        desc.gpu                 = GpuResidency::Failed;
        desc.gpu_payload_version = 0;
        desc.upload_input = GpuUploadInput::None;
        desc.upload_input_version = 0;
        return ResidencyOutcome::Ok;
    }

    /**
     * 开始卸载 GPU 载荷。
     *
     * @param allow_lossy 显式允许丢弃 GPU 写入、且无法从 CPU/源恢复的内容。
     *        无损条件不成立且未显式允许 ⇒ `WouldLoseData`，状态不变。
     */
    inline ResidencyOutcome BeginGpuEvict(ResourceResidencyDesc &desc,
                                          const bool allow_lossy = false) noexcept
    {
        if (desc.gpu != GpuResidency::Resident)
            return ResidencyOutcome::Illegal;

        if (!CanEvictGpuLosslessly(desc) && !allow_lossy)
            return ResidencyOutcome::WouldLoseData;

        desc.gpu = GpuResidency::Evicting;
        return ResidencyOutcome::Ok;
    }

    inline ResidencyOutcome CompleteGpuEvict(ResourceResidencyDesc &desc) noexcept
    {
        if (desc.gpu != GpuResidency::Evicting)
            return ResidencyOutcome::Illegal;

        desc.gpu                 = GpuResidency::Absent;
        desc.gpu_payload_version = 0;
        desc.gpu_contents_dirty  = false;
        return ResidencyOutcome::Ok;
    }

    /// GPU 侧写入了内容：CPU 镜像不再代表最新数据。
    inline ResidencyOutcome MarkGpuContentsDirty(ResourceResidencyDesc &desc) noexcept
    {
        if (desc.gpu != GpuResidency::Resident)
            return ResidencyOutcome::Illegal;

        desc.gpu_contents_dirty = true;
        return ResidencyOutcome::Ok;
    }

    /// CPU 镜像被外部改写/失效（例如映射解除后内容不再可信）。
    inline ResidencyOutcome InvalidateCpuMirror(ResourceResidencyDesc &desc) noexcept
    {
        desc.mirror_valid = false;
        return ResidencyOutcome::Ok;
    }
}//namespace hgl
