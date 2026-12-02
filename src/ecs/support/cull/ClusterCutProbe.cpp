#include<hgl/ecs/support/cull/ClusterCutProbe.h>

#include<hgl/graph/core/GraphicsContext.h>
#include<hgl/graph/module/ShaderProgramManager.h>
#include<hgl/graph/geo/ClusterSelectionBuilder.h>
#include<hgl/graph/geo/ClusterReferenceCut.h>
#include<hgl/graph/ssbo/ClusterSelectionRows.h>
#include<hgl/graph/ssbo/ClusterWorkItem.h>
#include<hgl/log/Log.h>
#include<hgl/mtl/ShaderLibrarySource.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/VKQueue.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
#include<hgl/vk/buffer/IGPUBuffer.h>
#include<hgl/vk/pipeline/VKComputePipeline.h>
#include<hgl/vk/VKCommandBuffer.h>

#include <cstring>

namespace hgl::ecs{

namespace
{
    constexpr uint32_t kProbePushBytes = 56;   // 6×u64 + 2×u32，与 cluster_cut.comp 逐字段一致
    constexpr uint32_t kProbeLocalSize = 64;   // 与 cluster_cut.comp 的 local_size_x 一致

    /// 逐字段与 GLSL 的 `ClusterCutPush` 同序同型（u64 前置、u32 收尾）。
    struct ClusterCutPushConstants
    {
        uint64_t addr_work_item;
        uint64_t addr_meta;
        uint64_t addr_group;
        uint64_t addr_descriptor;
        uint64_t addr_selected;
        uint64_t addr_header;
        uint32_t threshold_bits;
        uint32_t selected_capacity;
    };

    static_assert(sizeof(ClusterCutPushConstants) == kProbePushBytes,
                  "ClusterCutPushConstants 必须与 cluster_cut.comp 的 push block 同宽");
}//namespace

ClusterCutProbe::~ClusterCutProbe()
{
    Shutdown();
}

void ClusterCutProbe::Shutdown()
{
    // pipeline 由 ShaderProgramManager 拥有（与 GPUCullSystem 同约定：不在这里 delete）
    pipeline_ = nullptr;
    context_ = nullptr;
}

bool ClusterCutProbe::Init(graph::GraphicsContext *context)
{
    if (!context)
    {
        GLogError(u8"[ClusterCutProbe] Init: context 为空");
        return false;
    }

    context_ = context;

    auto *shader_manager = context->GetMaterialManager();
    if (!shader_manager)
    {
        GLogError(u8"[ClusterCutProbe] Init: ShaderProgramManager 不可用");
        return false;
    }

    AnsiString source;
    const OSString shader_rel(OS_TEXT("module/cluster/cluster_cut.comp"));
    if (!graph::mtl::ReadShaderLibraryText(shader_rel, source) || source.IsEmpty())
    {
        GLogError(u8"[ClusterCutProbe] Init: 读不到着色器 %ls", shader_rel.c_str());
        return false;
    }

    pipeline_ = shader_manager->CreateComputePipeline("ClusterCutProbe.Pipeline", source, kProbePushBytes);
    if (!pipeline_)
    {
        GLogError(u8"[ClusterCutProbe] Init: compute 管线创建失败（见上面的编译诊断）");
        return false;
    }

    GLogInfo(u8"[ClusterCutProbe] compute 管线就绪（module/cluster/cluster_cut.comp）");
    return true;
}

bool ClusterCutProbe::Run(const graph::ClusterGeometryData &clusters,
                          const graph::ssbo::ClusterWorkItem &work_item,
                          const float threshold,
                          ClusterCutProbeResult &result)
{
    result = ClusterCutProbeResult{};

    auto reject = [&result](const char *why)
    {
        result.error = why;
        GLogError(u8"[ClusterCutProbe] %s", why);
        return false;
    };

    if (!pipeline_ || !context_)
        return reject("探针未初始化");

    auto *device = context_->GetDevice();
    if (!device)
        return reject("VkDevice 不可用");

    const uint32_t cluster_count = static_cast<uint32_t>(clusters.metas.GetCount());
    const uint32_t group_count = static_cast<uint32_t>(clusters.groups.GetCount());
    if (cluster_count == 0 || group_count == 0 || cluster_count > work_item.cluster_count)
        return reject("Cluster 数据与 WorkItem 不匹配");

    const uint32_t capacity = cluster_count;   // 最坏情况：整个 DAG 都被选中
    result.capacity = capacity;

    // ── CPU 参考 cut（同一 WorkItem、同一阈值）──
    hgl::ValueArray<graph::ssbo::ClusterSelectedRow> ref_rows;
    ref_rows.Resize(int(capacity));
    graph::ClusterCutStats ref_stats;
    const graph::ClusterAbiResult ref = graph::BuildClusterReferenceCut(
        clusters, threshold, work_item, capacity, ref_rows.GetData(), ref_stats);
    if (!ref.ok)
        return reject(ref.error ? ref.error : "参考 cut 失败");
    result.cpu_selected = ref_stats.selected_clusters;
    result.cpu_triangles = ref_stats.selected_triangles;
    result.cpu_valid = ref_stats.valid;
    result.closure_flips = ref_stats.closure_flips;
    result.tri_leaf = ref_stats.tri_leaf;
    result.tri_lowest = ref_stats.tri_lowest;
    result.hole_leaves = ref_stats.hole_leaves;
    result.duplicate_leaves = ref_stats.duplicate_leaves;
    result.substitute_mismatches = ref_stats.substitute_mismatches;

    // ── GPU 侧缓冲（探针私有：CPUVisible 便于直接 map 回读；带 BDA 供 buffer_reference 访问）──
    constexpr VkBufferUsageFlags kUsage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    graph::DeviceBuffer *buf_work_item = nullptr;
    graph::DeviceBuffer *buf_meta = nullptr;
    graph::DeviceBuffer *buf_group = nullptr;
    graph::DeviceBuffer *buf_selected = nullptr;
    graph::DeviceBuffer *buf_header = nullptr;

    auto cleanup = [&]()
    {
        delete buf_work_item;
        delete buf_meta;
        delete buf_group;
        delete buf_selected;
        delete buf_header;
    };

    graph::ssbo::ClusterSelectionHeader header{};   // 全 0：计数 0、无溢出、stage=Idle

    buf_work_item = device->CreateBuffer(kUsage, sizeof(graph::ssbo::ClusterWorkItem),
                                         &work_item, graph::BufferAllocPolicy::CPUVisible);
    buf_meta = device->CreateBuffer(kUsage, sizeof(graph::ssbo::ClusterMetaRow) * cluster_count,
                                    clusters.metas.GetData(), graph::BufferAllocPolicy::CPUVisible);
    buf_group = device->CreateBuffer(kUsage, sizeof(graph::ssbo::ClusterGroupRow) * group_count,
                                     clusters.groups.GetData(), graph::BufferAllocPolicy::CPUVisible);
    buf_selected = device->CreateBuffer(kUsage, sizeof(graph::ssbo::ClusterSelectedRow) * capacity,
                                        nullptr, graph::BufferAllocPolicy::CPUVisible);
    buf_header = device->CreateBuffer(kUsage, sizeof(graph::ssbo::ClusterSelectionHeader),
                                      &header, graph::BufferAllocPolicy::CPUVisible);

    if (!buf_work_item || !buf_meta || !buf_group || !buf_selected || !buf_header)
    {
        cleanup();
        return reject("探针缓冲创建失败");
    }

    ClusterCutPushConstants pc{};
    pc.addr_work_item = device->GetBufferDeviceAddressAligned16(buf_work_item->GetBuffer());
    pc.addr_meta = device->GetBufferDeviceAddressAligned16(buf_meta->GetBuffer());
    pc.addr_group = device->GetBufferDeviceAddressAligned16(buf_group->GetBuffer());
    // 本 kernel 暂未读描述符池；仍然下发，便于后续扩展三角形统计而不改 push 布局
    pc.addr_descriptor = 0;
    pc.addr_selected = device->GetBufferDeviceAddressAligned16(buf_selected->GetBuffer());
    pc.addr_header = device->GetBufferDeviceAddressAligned16(buf_header->GetBuffer());
    std::memcpy(&pc.threshold_bits, &threshold, sizeof(uint32_t));
    pc.selected_capacity = capacity;

    // ── 记录 + 提交 + 等待 ──
    graph::DeviceQueue *queue = device->CreateQueue("ClusterCutProbe.Queue", 1);
    if (!queue)
    {
        cleanup();
        return reject("队列创建失败");
    }

    bool submitted = false;
    {
        const VkCommandBuffer cb = device->CreateCommandBuffer("ClusterCutProbe.Cmd");
        if (cb == VK_NULL_HANDLE)
        {
            delete queue;
            cleanup();
            return reject("命令缓冲分配失败");
        }

        VkCommandBufferBeginInfo begin_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        if (vkBeginCommandBuffer(cb, &begin_info) != VK_SUCCESS)
        {
            delete queue;
            cleanup();
            return reject("vkBeginCommandBuffer 失败");
        }

        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, static_cast<VkPipeline>(*pipeline_));
        vkCmdPushConstants(cb, pipeline_->GetPipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT,
                           0, kProbePushBytes, &pc);
        vkCmdDispatch(cb, (cluster_count + kProbeLocalSize - 1) / kProbeLocalSize, 1, 1);

        if (vkEndCommandBuffer(cb) != VK_SUCCESS)
        {
            delete queue;
            cleanup();
            return reject("vkEndCommandBuffer 失败");
        }

        const VkCommandBuffer cbs[1] = {cb};
        submitted = queue->Submit(cbs, 1, nullptr, 0, nullptr, 0);
        if (submitted && !queue->WaitLastSubmitFence())
            submitted = false;
    }

    delete queue;

    if (!submitted)
    {
        cleanup();
        return reject("compute 提交或 fence 等待失败");
    }

    // ── 回读 ──
    const auto *gpu_header = static_cast<const graph::ssbo::ClusterSelectionHeader *>(
        buf_header->GetGPUBuffer()->Map(0, sizeof(graph::ssbo::ClusterSelectionHeader)));
    if (!gpu_header)
    {
        cleanup();
        return reject("header 映射失败");
    }

    const graph::ssbo::ClusterSelectionHeader read_header = *gpu_header;
    buf_header->GetGPUBuffer()->Unmap();

    const uint32_t gpu_count = (read_header.selected_count < capacity) ? read_header.selected_count : capacity;

    hgl::ValueArray<graph::ssbo::ClusterSelectedRow> gpu_rows;
    gpu_rows.Resize(int(capacity));
    if (gpu_count != 0)
    {
        const auto *mapped = static_cast<const graph::ssbo::ClusterSelectedRow *>(
            buf_selected->GetGPUBuffer()->Map(0, sizeof(graph::ssbo::ClusterSelectedRow) * gpu_count));
        if (!mapped)
        {
            cleanup();
            return reject("selected 映射失败");
        }
        std::memcpy(gpu_rows.GetData(), mapped, sizeof(graph::ssbo::ClusterSelectedRow) * gpu_count);
        buf_selected->GetGPUBuffer()->Unmap();
    }

    cleanup();

    result.ran = true;
    result.gpu_selected = read_header.selected_count;
    result.gpu_overflow = read_header.overflow_flags;

    const graph::ClusterCutParityReport parity =
        graph::CompareClusterCutSets(gpu_rows.GetData(), gpu_count, ref_rows.GetData(), result.cpu_selected);

    result.equal = parity.equal;
    result.missing = parity.missing;
    result.extra = parity.extra;
    result.descriptor_mismatch = parity.descriptor_mismatch;

    if (read_header.overflow_flags != 0)
    {
        // 溢出批次按契约作废（不提交半张图），但对拍仍要报出来，便于定位容量口径
        result.equal = false;
        result.error = "Selected 表溢出（capacity 不足）";
        return false;
    }

    if (!result.equal)
    {
        result.error = "GPU 选中集合与 CPU 参考 cut 不一致";
        GLogError(u8"[ClusterCutProbe] 不一致：missing=%u extra=%u descriptor_mismatch=%u（cpu=%u gpu=%u）",
                  parity.missing, parity.extra, parity.descriptor_mismatch,
                  result.cpu_selected, result.gpu_selected);
        return false;
    }

    return true;
}

}//namespace hgl::ecs
