#pragma once

#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/type/String.h>

namespace hgl::scene::impostor
{
    enum class ImpostorExportReason : uint8_t
    {
        Ok = 0,
        InvalidInput,
        InvalidPath,
        AlreadyExists,
        IoFailed,
        Cancelled,
    };

    using ImpostorExportCancelFunc = bool (*)(void *context);

    struct ImpostorExportOptions
    {
        /// 用户指定的导出父目录；实际文件写入其下的 <sanitized snapshot name>/ 子目录，
        /// 不覆盖无关用户资产。
        OSString output_directory;
        bool write_png = true;
        bool write_tga = true;
        /// 目标文件已存在时默认拒绝；显式开启才允许替换。
        bool overwrite_existing = false;
        ImpostorExportCancelFunc should_cancel = nullptr;
        void *cancel_context = nullptr;
    };

    struct ImpostorExportResult
    {
        ImpostorExportReason reason = ImpostorExportReason::Ok;
        AnsiString message;
        /// UTF-8 绝对/调用方相对路径；失败时为空。
        AnsiString metadata_path;
        AnsiString output_directory;
        uint32_t image_count = 0u;
        uint32_t png_count = 0u;
        uint32_t tga_count = 0u;

        bool IsOk() const noexcept { return reason == ImpostorExportReason::Ok; }
    };

    const char *GetImpostorExportReasonName(ImpostorExportReason reason) noexcept;

    /// 显式导出 CPU 捕获数据：每个已启用通道、每个视角写出 8-bit RGBA PNG 和/或
    /// 32-bit TGA，并在全部图像就绪后最后落盘 metadata TOML（含视角、捕获矩阵、
    /// 通道语义、文件布局与源依赖）。所有图像先写临时目录，成功后才原子改名。
    /// 失败/取消会清理临时与已改名输出，不留下标记 complete 的元数据。
    bool ExportImpostorCapture(const ImpostorCaptureData &capture,
                               const ImpostorExportOptions &options,
                               ImpostorExportResult &out);

    /// 附带 snapshot 元数据（bounds/resolved_model_path）的重载；要求 snapshot
    /// 的 spec/布局/视角帧与 capture 一致，否则 InvalidInput。
    bool ExportImpostorCapture(const ImpostorSnapshot &metadata,
                               const ImpostorCaptureData &capture,
                               const ImpostorExportOptions &options,
                               ImpostorExportResult &out);

    /// 从实时 GPU 快照显式按需读回全部通道与视角，解码为 8-bit RGBA 并导出
    /// PNG/TGA 与元数据 TOML（供外部 TexConv 离线处理，运行时不做 Tex2D 转换）。
    bool ExportImpostorSnapshot(GraphicsContext *gc,
                                const ImpostorSnapshot &snapshot,
                                const ImpostorExportOptions &options,
                                ImpostorExportResult &out);
}
