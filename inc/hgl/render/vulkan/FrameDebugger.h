#pragma once

#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl
{
namespace render
{
namespace vulkan
{
class IRenderTarget;
class Buffer;
}
}
}

namespace hgl::render::vulkan
{

class FrameDebugger
{
public:
    static constexpr uint32_t kMaxRequests = 8;
    static constexpr uint32_t kMaxBufferBytes = 4096;

    enum class RequestKind : uint32_t
    {
        None,
        ColorTarget,
        DepthTarget,
        Buffer
    };

    struct CaptureRequest
    {
        RequestKind kind = RequestKind::None;
        char name[128] = {};
        IRenderTarget *render_target = nullptr;
        Buffer *buffer = nullptr;
        uint32_t color_index = 0;
        uint32_t buffer_offset = 0;
        uint32_t buffer_size = 0;
    };

    struct CaptureResult
    {
        bool valid = false;
        CaptureRequest request;
        uint32_t width = 0;
        uint32_t height = 0;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t pixel_size = 0;
        uint64_t byte_count = 0;
        double min_value = 0.0;
        double max_value = 0.0;
        double average = 0.0;
        uint64_t nan_count = 0;
        uint64_t inf_count = 0;
        char dump_path[256] = {};
        const char *error = nullptr;
        uint64_t capture_id = 0;
    };

    struct CameraSnapshot
    {
        bool valid = false;
        float inverse_vp[16] = {};
        float vp[16] = {};
        float inverse_view[16] = {};
        float inverse_projection[16] = {};
        float znear = 0.0f;
        float zfar = 0.0f;
        uint32_t use_reversed_z = 0;
    };

    struct PipelineInspectionSnapshot
    {
        bool valid = false;
        uint32_t schema_version = 2;
        uint64_t world_id = 0;
        uint32_t frame_serial = 0;
        uint64_t snapshot_sequence = 0;
        uint64_t published_at_ms = 0;
        bool collect_available = false;
        bool collect_complete = false;
        bool batch_available = false;
        bool gpu_cull_available = false;
        bool gpu_execution_available = false;
        uint32_t scene_primitives = 0;
        uint32_t passed_can_render = 0;
        uint32_t collect_candidates = 0;
        uint32_t collected_items = 0;
        uint32_t batched_items = 0;
        uint32_t batch_count = 0;
        uint32_t gpu_draw_count = 0;
        bool gpu_draw_count_available = false;

        bool fast_path_engaged = false;
        bool last_collect_steady = false;
        bool has_pending_resources = false;
        bool snapshot_ready = false;
        uint64_t snapshot_topology_rev = 0;
        uint64_t world_topology_rev = 0;
        uint32_t snapshot_item_count = 0;

        uint32_t dropped_invisible = 0;
        uint32_t dropped_no_owner = 0;
        uint32_t dropped_no_transform = 0;
        uint32_t dropped_mobility = 0;
        uint32_t dropped_other = 0;
        uint32_t pending_material_resources = 0;
        uint32_t pending_geometry_resources = 0;

        uint64_t scene_prepass_us = 0;
        uint64_t pre_begin_frame_us = 0;
        uint64_t transform_submit_us = 0;
        uint64_t camera_publish_us = 0;
        uint64_t collect_phase_us = 0;
        uint64_t collect_cache_replay_us = 0;
        uint64_t sync_world_addresses_us = 0;
        uint64_t batch_phase_us = 0;
        uint64_t buffer_commit_us = 0;
        uint64_t buffer_upload_us = 0;
        uint64_t frame_sync_us = 0;
        uint64_t draw_record_us = 0;
        uint64_t submit_present_us = 0;
        uint32_t vram_readback_count = 0;
        uint32_t vram_readback_collect = 0;
        uint32_t vram_readback_batch = 0;
        uint32_t vram_readback_other = 0;

        static constexpr uint32_t kMaxSampleDrops = 16;
        struct DropSample
        {
            char entity_name[64] = {};
            uint32_t entity_id = 0;
            char stage[32] = {};
            char reason[32] = {};
            char detail[64] = {};
        };
        uint32_t drop_sample_count = 0;
        bool drop_sample_truncated = false;
        DropSample drop_samples[kMaxSampleDrops];

        static constexpr uint32_t kMaxTraceSamples = 64;
        struct TraceSample
        {
            uint32_t entity_id = UINT32_MAX;
            uint32_t generation = 0;
            bool pending_geometry = false;
            bool pending_material = false;
            uint32_t batch_index = UINT32_MAX;
            char entity_name[64] = {};
            char collect_status[16] = "unknown";
            char collect_reason[32] = {};
            char batch_status[16] = "unknown";
            char batch_reason[32] = {};
        };
        uint32_t trace_sample_count = 0;
        bool trace_sample_truncated = false;
        TraceSample trace_samples[kMaxTraceSamples];

        // ── 两阶段剔除与实体世代诊断（提交后由 GPUCullSystem 合并）──
        bool     cull_diagnostics_available = false;
        bool     cull_streams_available     = false;
        uint32_t early_draw_count           = 0;   ///< CullOutputStream::MainEarly
        uint32_t late_draw_count            = 0;   ///< CullOutputStream::MainLate
        uint32_t shadow_draw_count          = 0;   ///< CullOutputStream::Shadow
        uint32_t hzb_mode                   = 0;   ///< 0 Off / 1 Single / 2 TwoPhase
        bool     history_valid              = false; ///< 提交后的 PartHistoryFrameState.valid
        uint32_t history_read_index         = 0;
        uint32_t history_write_index        = 1;
        uint32_t zero_gen_active_count      = 0;   ///< Active 且 generation == 0 的实体数

        // ── 本帧 HZB 归约来源（CullDiagnostics 透传）──
        uint32_t hzb_width                  = 0;
        uint32_t hzb_height                 = 0;
        uint32_t hzb_mip_count              = 0;
        bool     hzb_reversed_z             = false;
        uint32_t hzb_build_mask             = 0;   ///< bit0 Early / bit1 Final / bit2 Single
        uint32_t hzb_reduce_count           = 0;
    };

    /// 提交后回填的两阶段剔除诊断；仅合并到同 world/frame 的最近快照。
    struct CullDiagnosticsUpdate
    {
        bool     available            = false;
        bool     counts_available     = false;
        uint32_t early_draw_count     = 0;
        uint32_t late_draw_count      = 0;
        uint32_t shadow_draw_count    = 0;
        uint32_t hzb_mode             = 0;
        bool     history_valid        = false;
        uint32_t history_read_index   = 0;
        uint32_t history_write_index  = 1;
        uint32_t zero_gen_active_count = 0;
        uint32_t hzb_width             = 0;
        uint32_t hzb_height            = 0;
        uint32_t hzb_mip_count         = 0;
        bool     hzb_reversed_z        = false;
        uint32_t hzb_build_mask        = 0;
        uint32_t hzb_reduce_count      = 0;
    };

    struct CpuProfileSnapshot
    {
        bool valid = false;
        uint64_t frame_time_us = 0;
        uint64_t scene_prepass_us = 0;
        uint64_t acquire_swapchain_us = 0;
        uint64_t pre_begin_frame_us = 0;
        uint64_t render_core_begin_us = 0;
        uint64_t transform_submit_us = 0;
        uint64_t camera_publish_us = 0;
        uint64_t collect_phase_us = 0;
        uint64_t collect_cache_replay_us = 0;
        uint64_t collect_main_loop_us = 0;
        uint64_t sync_world_addresses_us = 0;
        uint64_t batch_phase_us = 0;
        uint64_t buffer_commit_us = 0;
        uint64_t buffer_upload_us = 0;
        uint64_t frame_sync_us = 0;
        uint64_t begin_render_pass_us = 0;
        uint64_t draw_record_us = 0;
        uint64_t end_frame_us = 0;
        uint64_t submit_present_us = 0;
        uint64_t app_tick_us = 0;

        uint32_t collect_items = 0;
        uint32_t vram_readback_count = 0;
        uint32_t vram_readback_collect = 0;
        uint32_t vram_readback_batch = 0;
        uint32_t vram_readback_other = 0;
    };

    /// 间接绘制派发追踪（CPU 侧真值）。
    /// 解决"ICB 有命令但画面无几何"这类静默故障：GPU 状态读不到时，
    /// 至少能确定某条 `vkCmdDrawMeshTasksIndirect` 是否真的发出、偏移与条数是多少。
    enum class DispatchStage : uint32_t
    {
        PassStreamExpansion = 1,    ///< `Render()` 按 pass/流掩码展开出一条流（此时尚未 flush）
        IndirectFlush       = 2,    ///< `ProcIndirectRender()` 进入间接 flush 汇总点
    };

    struct DispatchTraceEntry
    {
        uint64_t timestamp_ms       = 0;
        uint32_t sequence           = 0;
        uint32_t stage              = 0;    ///< `DispatchStage`
        uint32_t stream             = 0;    ///< `CullOutputStream`
        uint32_t pass_index         = 0;
        uint32_t cmd_base           = 0;    ///< 实际传给 DrawMeshTasksIndirect 的命令序号
        uint32_t cmd_count          = 0;
        uint32_t slice_cmd_base     = 0;
        uint32_t slice_inst_base    = 0;
        uint32_t slice_inst_rows    = 0;
        uint32_t gpu_driven         = 0;
        uint32_t has_icb            = 0;
        uint32_t slice_valid        = 0;
        uint32_t issued             = 0;    ///< 1 = 真的调用了 DrawMeshTasksIndirect
    };

    static void RecordDispatchTrace(const DispatchTraceEntry &entry);
    /// 由新到旧填充 `out`，返回实际条目数（最多 `capacity`）。
    static uint32_t CopyDispatchTrace(DispatchTraceEntry *out,uint32_t capacity);
    static AnsiString GetDispatchTraceJSON(uint32_t max_entries=64);

    static uint32_t RequestColor(IRenderTarget *target,const char *name,uint32_t color_index=0);
    static uint32_t RequestDepth(IRenderTarget *target,const char *name);
    static uint32_t RequestBuffer(Buffer *buffer,const char *name,uint32_t offset=0,uint32_t size=0);

    static uint32_t CollectPending();
    static uint32_t GetResultCount();
    /// Only call on the collecting thread when no collection is in progress.
    /// The returned pointer is invalidated by subsequent collection.
    static const CaptureResult *GetResult(uint32_t index);
    static AnsiString GetLatestResultJSON();
    static void SetCameraSnapshot(const ::hgl::graph::CameraInfo *camera);
    static CameraSnapshot GetCameraSnapshot();
    static AnsiString GetCameraSnapshotJSON();
    static void SetCpuProfile(const CpuProfileSnapshot &profile);
    static CpuProfileSnapshot GetCpuProfile();
    static AnsiString GetCpuProfileJSON();
    static void SetPipelineInspection(const PipelineInspectionSnapshot &snapshot);
    /// 暂存快照，等主帧提交并采集剔除诊断后由 `CommitHeldPipelineInspection` 一次性发布
    /// （避免 MCP 在批阶段与帧末之间读到缺少 cull_streams/part_history 的半成品）。
    static void HoldPipelineInspection(const PipelineInspectionSnapshot &snapshot);
    static void CommitHeldPipelineInspection(uint64_t world_id, uint32_t frame_serial, const CullDiagnosticsUpdate &diagnostics);
    static void UpdatePipelineInspectionTimings(uint64_t world_id, uint32_t frame_serial, const PipelineInspectionSnapshot &timings);
    static void UpdatePipelineInspectionCullDiagnostics(uint64_t world_id, uint32_t frame_serial, const CullDiagnosticsUpdate &diagnostics);
    static PipelineInspectionSnapshot GetPipelineInspection();
    static bool GetPipelineInspection(uint64_t world_id,uint32_t frame_serial,
                                      PipelineInspectionSnapshot &snapshot);
    static AnsiString GetPipelineInspectionJSON(uint64_t world_id=0,uint32_t frame_serial=0);
    static AnsiString TraceEntityPipelineJSON(const char *name_or_id,
                                               uint64_t world_id=0,uint32_t frame_serial=0);
};
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
