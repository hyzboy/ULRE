#pragma once

#include <hgl/scene/SceneIncludes.h>
#include <hgl/scene/texture/TextureMipStreaming.h>
#include <hgl/asset/LoadedFileManager.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl::render::vulkan { class BindlessTextureManager; }

namespace hgl::scene
{
    class TextureManager;

    struct TextureMipStreamBudget
    {
        uint64 io_bytes_per_frame = 4ull * 1024ull * 1024ull;       ///< 元数据 + 有效载荷准入
        uint64 upload_bytes_per_frame = 16ull * 1024ull * 1024ull;  ///< 新提交上传任务的源字节
        uint64 max_inflight_bytes = 80ull * 1024ull * 1024ull;      ///< IO + 已读待上传占用
        uint32 max_requests_per_frame = 2;
        uint32 max_upload_tasks_per_frame = 2;
    };

    struct TextureMipStreamStatistics
    {
        uint64 io_bytes = 0;             ///< 成功读取的有效载荷字节
        uint64 uploaded_bytes = 0;       ///< 已完成上传的逻辑载荷字节
        uint32 io_requests = 0;
        uint32 upload_tasks = 0;
        uint32 header_reads = 0;
        uint32 strict_errors = 0;
        uint64 reserved_bytes = 0;
        uint64 frame_io_bytes = 0;
        uint64 frame_upload_bytes = 0;
    };

    enum class TextureMipStreamPhase : uint8
    {
        HeaderQueued = 0,
        HeaderReading,
        WaitingAllocation,
        TailReading,
        TailUpload,
        Sampleable,
        Refining,
        Complete,
        Paused,
        Failed,
    };

    struct TextureMipStreamStatus
    {
        TextureMipStreamPhase phase = TextureMipStreamPhase::HeaderQueued;
        TextureMipError error = TextureMipError::None;
        uint32 allocated_width = 0;
        uint32 allocated_height = 0;
        uint32 allocated_mipmaps = 0;
        uint32 published_base_mip = 0;
        uint32 published_mip_count = 0;
        uint32 desired_dimension = 0;
        uint32 desired_target_mip = 0;
        uint64 io_bytes = 0;
        uint64 uploaded_bytes = 0;
        bool active = true;
    };

    /**
     * 非 Sparse 的受管 Mip 流送。
     * 复用 LoadedFileManager 与 GpuUploadQueue；分配尺寸在创建时固定，需求只控制
     * 已读/已上传进度。缺失必需 Mip/范围能力直接失败，不生成、不缩放、不整读。
     */
    class TextureMipStreamer final : private LoadedFileHandler
    {
        struct Op;
        struct Route;
        TextureManager *manager = nullptr;
        ::hgl::render::vulkan::BindlessTextureManager *bindless = nullptr;
        TextureMipStreamBudget budget;
        ValueArray<Op *> operations;
        ValueArray<Route *> routes;
        TextureMipStreamStatistics stats;
        int schedule_cursor = 0;
        bool stopping = false;

        Op *FindOp(const hgl::TextureHandle &handle) const;
        Op *FindOpByTask(uint64 task_id) const;
        Route *FindRoute(FileLoadId id) const;
        Op *EnsureOp(const hgl::TextureHandle &handle);
        void ReleaseOp(Op *op);
        void FailAsset(Op *op, TextureMipError error, const char *detail);
        bool SubmitRange(Op *op, uint64 offset, uint64 length, uint64 reserved_bytes, uint8 kind);
        bool SubmitRangeForFile(Op *op, const OSString &filename, uint64 offset, uint64 length,
                                uint64 reserved_bytes, uint8 kind, uint32 layer);
        bool SubmitWholeForFile(Op *op, const OSString &filename, uint8 kind, uint32 layer);
        bool ResolveLayerFile(Op *op, uint32 layer, OSString &out);
        void OnArraySpecLoaded(Op *op, const LoadedFile *file);
        void OnArrayHeaderLoaded(Op *op, const LoadedFile *file, uint32 layer);
        void ScheduleArray(Op *op, uint32 &submitted_requests, uint32 &submitted_uploads);
        void Schedule();
        void OnHeaderLoaded(Op *op, const LoadedFile *file);
        void OnPayloadLoaded(Op *op, const LoadedFile *file, uint8 kind);
        void PublishView(Op *op, uint32 base_mip);
        void CleanupLostOp(Op *op);
        bool FitInitialTailToBudget(Op *op, uint64 hard_cap, uint32 layers);

        void OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file) override;
        void OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error) override;
        void OnFileCancelled(const FileLoadTicket &ticket) override;

        static void OnUploadFinished(GpuUploadTask *task, void *user_data);

    public:
        explicit TextureMipStreamer(TextureManager *tm);
        ~TextureMipStreamer() override;

        void SetBudget(const TextureMipStreamBudget &value) { budget = value; }
        const TextureMipStreamBudget &GetBudget() const { return budget; }
        void SetBindless(::hgl::render::vulkan::BindlessTextureManager *value) { bindless = value; }

        /// 当前需求：desired_dimension 会被裁剪到预计算分配上限，不改变分配。
        bool SetDemand(const hgl::TextureHandle &handle, uint32 desired_dimension, bool active = true);
        bool ClearDemand(const hgl::TextureHandle &handle);
        /// 调用方提交可见候选的世界尺寸/相机距离/视场/目标高度，自动估算并裁剪当前需求；不改变固定分配。
        bool SetScreenDemand(const hgl::TextureHandle &handle,float world_size,float distance_to_camera,
                             float vertical_fov_radians,uint32 viewport_height,float texels_per_screen_pixel=1.0f,
                             bool active=true,bool explicit_override=true);
        bool IsDemandActive(const hgl::TextureHandle &handle) const;
        /// 每帧自动需求聚合：恢复全部非显式目标，累加可见消费者的最大需求，再提交。
        void BeginAutoDemand();
        void AccumulateAutoDemand(const hgl::TextureHandle &handle, uint32 desired_dimension, bool active);
        void CommitAutoDemand();
        bool GetStreamStatus(const hgl::TextureHandle &handle, TextureMipStreamStatus &result) const;
        const TextureMipStreamStatistics &GetStatistics() const { return stats; }

        /// 队列泵送前调用：收集需求、准入 IO 与上传、在安全完成水位发布描述符。
        void Update(LoadedFileManager *load_manager);
        /// 关闭前取消未开始/在途 IO，等待回调开销；在飞 GPU 任务由上传队列结算。
        void Shutdown(LoadedFileManager *load_manager);
    };
}