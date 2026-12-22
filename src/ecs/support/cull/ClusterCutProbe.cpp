#include<hgl/ecs/support/cull/ClusterCutProbe.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>

#include<hgl/ecs/support/cull/ClusterWorkItemGen.h>
#include<hgl/ecs/support/cull/CullComputeUse.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/scene/geo/ClusterSelectionBuilder.h>
#include<hgl/scene/geo/ClusterReferenceCut.h>
#include<hgl/scene/ssbo/ClusterSelectionRows.h>
#include<hgl/scene/ssbo/ClusterCutParams.h>
#include<hgl/scene/ssbo/ClusterWorkItem.h>
#include<hgl/type/Smart.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/GPUBuffer.h>
#include<hgl/render/vulkan/pipeline/VKComputePipeline.h>

#include <cmath>
#include <cstring>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs{

namespace
{
    constexpr uint32_t kProbePushBytes = sizeof(uint64_t);
    constexpr uint32_t kProbeLocalSize = 64;   // cluster_cut.comp / cluster_group_nf.comp 的 local_size_x
    constexpr uint32_t kProbeClosureLocalSize = 1;  // cluster_closure.comp：一个 work item 一个 invocation
    constexpr uint32_t kProbeDiagWords = 4;    // diag 表长度（contract §4.2f）
    constexpr uint32_t kProbeMaxBatchItems = 8;  // C3-3 批次上限（多 Geometry 同批对拍）

    constexpr uint32_t kPushModeCamera = 1u << 0;
    constexpr uint32_t kPushModeL2W    = 1u << 1;  // §4.2g：逐实例 LocalToWorld

    /// float → 位模式（push 按 u32 传，GLSL 侧 uintBitsToFloat 还原，避免布局歧义）
    inline uint32_t FloatBits(float v)
    {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(uint32_t));
        return bits;
    }

}//namespace

ClusterCutProbe::~ClusterCutProbe()
{
    Shutdown();
}

void ClusterCutProbe::Shutdown()
{
    if (pending_.queue)
    {
        MLogErrorF(ECSCull,"[ClusterCutProbe] 提交尚未回收，拒绝关闭");
        return;
    }
    // pipeline 由 ShaderProgramManager 拥有（与 GPUCullSystem 同约定：不在这里 delete）
    pipeline_ = nullptr;
    pipeline_nf_ = nullptr;
    pipeline_closure_ = nullptr;
    context_ = nullptr;
}

bool ClusterCutProbe::WaitPending(ClusterWorkItemGen *gen, uint64_t timeout_ns)
{
    if (!pending_.queue || timeout_ns == UINT64_MAX)
    {
        MLogErrorF(ECSCull,"[ClusterCutProbe] 待回收提交不存在或等待超时不有限");
        return false;
    }
    if (!pending_.queue->WaitLastSubmitFence(true, timeout_ns))
    {
        if (pending_.queue->IsDeviceLost())
            MLogErrorF(ECSCull,"[ClusterCutProbe] 设备丢失，无法证明提交完成");
        return false;
    }
    if (pending_.chain)
    {
        if (!gen || !gen->StreamTryRetire(pending_.slot, *pending_.queue))
        {
            MLogErrorF(ECSCull,"[ClusterCutProbe] 生成链的原始帧槽无法退役");
            return false;
        }
        // StreamTryRetire 已 reset 并确认用途集（含探针登记的用途）；自建 CB 在此安全销毁。
        delete pending_.cmd;
        pending_.cmd = nullptr;
    }
    else if (pending_.cmd)
    {
        if (vkResetCommandBuffer(static_cast<VkCommandBuffer>(*pending_.cmd), 0) != VK_SUCCESS)
        {
            MLogErrorF(ECSCull,"[ClusterCutProbe] 已完成的探针命令缓冲重置失败");
            return false;
        }
        pending_.cmd->ConfirmUseReset("probe-wait-pending");
        delete pending_.cmd;
        pending_.cmd = nullptr;
    }

    hgl::AutoDelete<::hgl::render::vulkan::Queue> queue(pending_.queue);
    if (buffer_manager_)
    {
        buffer_manager_->ReleaseByHandle((pending_.work_item)->GetHandle(), (pending_.work_item)->GetBufferKind(), "cluster-cut");
        buffer_manager_->ReleaseByHandle((pending_.meta)->GetHandle(), (pending_.meta)->GetBufferKind(), "cluster-cut");
        buffer_manager_->ReleaseByHandle((pending_.group)->GetHandle(), (pending_.group)->GetBufferKind(), "cluster-cut");
        buffer_manager_->ReleaseByHandle((pending_.selected)->GetHandle(), (pending_.selected)->GetBufferKind(), "cluster-cut");
        buffer_manager_->ReleaseByHandle((pending_.header)->GetHandle(), (pending_.header)->GetBufferKind(), "cluster-cut");
        buffer_manager_->ReleaseByHandle((pending_.nf)->GetHandle(), (pending_.nf)->GetBufferKind(), "cluster-cut");
        buffer_manager_->ReleaseByHandle((pending_.diag)->GetHandle(), (pending_.diag)->GetBufferKind(), "cluster-cut");
        buffer_manager_->ReleaseByHandle((pending_.l2w)->GetHandle(), (pending_.l2w)->GetBufferKind(), "cluster-cut");
        buffer_manager_->ReleaseByHandle((pending_.params)->GetHandle(), (pending_.params)->GetBufferKind(), "cluster-cut");
    }
    else
    {
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_.work_item);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_.meta);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_.group);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_.selected);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_.header);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_.nf);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_.diag);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_.l2w);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_.params);
    }
    pending_ = PendingDispatch{};
    return true;
}

bool ClusterCutProbe::Init(scene::GraphicsContext *context)
{
    if (pending_.queue)
    {
        MLogErrorF(ECSCull,"[ClusterCutProbe] 提交尚未回收，拒绝重新初始化");
        return false;
    }
    if (!context)
    {
        MLogErrorF(ECSCull,"[ClusterCutProbe] Init: context 为空");
        return false;
    }

    // rh5-cull-history（R4）：本探针是帧槽流的**验证消费者**，非生产帧接线。
    // ClusterWorkItemGen 的流生产默认关闭（C4 未落地），此处显式 opt-in 后
    // StreamPrepare/Record/Submit 方对本探针可用。
    ClusterWorkItemGen::SetStreamProductionEnabled(true);

    context_ = context;
    buffer_manager_ = context->GetBufferManager();
    if (!buffer_manager_)
    {
        MLogErrorF(ECSCull,"[ClusterCutProbe] Init: BufferManager 不可用");
        context_ = nullptr;
        return false;
    }

    auto *shader_manager = context->GetMaterialManager();
    if (!shader_manager)
    {
        MLogErrorF(ECSCull,"[ClusterCutProbe] Init: ShaderProgramManager 不可用");
        return false;
    }

    auto make_pipeline = [shader_manager](const OSString &rel, const char *name) -> ::hgl::render::vulkan::ComputePipeline *
    {
        AnsiString source;
        if (!::hgl::scene::assets::ReadShaderLibraryText(rel, source) || source.IsEmpty())
        {
            MLogErrorF(ECSCull,"[ClusterCutProbe] Init: 读不到着色器 {}", rel.c_str());
            return nullptr;
        }
        ::hgl::render::vulkan::ComputePipeline *pipeline =
            shader_manager->CreateComputePipeline(name, source, kProbePushBytes);
        if (!pipeline)
            MLogErrorF(ECSCull,"[ClusterCutProbe] Init: compute 管线创建失败（{}，见上面的编译诊断）", rel.c_str());
        return pipeline;
    };

    pipeline_ = make_pipeline(OS_TEXT("module/cluster/cluster_cut.comp"), "ClusterCutProbe.Pipeline");
    pipeline_nf_ = make_pipeline(OS_TEXT("module/cluster/cluster_group_nf.comp"), "ClusterCutProbe.PipelineNF");
    pipeline_closure_ = make_pipeline(OS_TEXT("module/cluster/cluster_closure.comp"), "ClusterCutProbe.PipelineClosure");

    if (!pipeline_ || !pipeline_nf_ || !pipeline_closure_)
    {
        Shutdown();
        return false;
    }

    // C03：取三核的本体身份，派发前据此登记 Read 用途（裸指针退休侧不可见）。
    pipeline_handle_         = shader_manager->HandleOfComputePipeline(pipeline_);
    pipeline_nf_handle_      = shader_manager->HandleOfComputePipeline(pipeline_nf_);
    pipeline_closure_handle_ = shader_manager->HandleOfComputePipeline(pipeline_closure_);

    MLogInfoF(ECSCull,"[ClusterCutProbe] compute 管线就绪（cut / group_nf / closure 三核，push {}B）",
             kProbePushBytes);
    return true;
}

bool ClusterCutProbe::Run(const scene::ClusterGeometryData &clusters,
                          const scene::ssbo::ClusterWorkItem &work_item,
                          const float threshold,
                          ClusterCutProbeResult &result)
{
    result = ClusterCutProbeResult{};

    auto reject = [&result](const char *why)
    {
        result.error = why;
        MLogErrorF(ECSCull,"[ClusterCutProbe] {}", why);
        return false;
    };

    if (!pipeline_ || !context_)
        return reject("探针未初始化");

    const uint32_t cluster_count = static_cast<uint32_t>(clusters.metas.GetCount());
    const uint32_t group_count = static_cast<uint32_t>(clusters.groups.GetCount());
    if (cluster_count == 0 || group_count == 0 || cluster_count > work_item.cluster_count)
        return reject("Cluster 数据与 WorkItem 不匹配");

    const uint32_t capacity = cluster_count;   // 最坏情况：整个 DAG 都被选中
    result.capacity = capacity;

    // ── CPU 参考 cut（同一 WorkItem、同一阈值）──
    hgl::ValueArray<scene::ssbo::ClusterSelectedRow> ref_rows;
    ref_rows.Resize(int(capacity));
    scene::ClusterCutStats ref_stats;
    const scene::ClusterAbiResult ref = scene::BuildClusterReferenceCut(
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

    return RunGpu(clusters, work_item, capacity, ref_rows, false, threshold, nullptr, result);
}

// ── C3-3：派发段（单/多 work item 共用）：上传或直指共享池 → 派发 → 回读 ──
// 只读三表（meta / group / descriptor）在 `pool_.addr_meta != 0` 时**直接用 C1 上传的全局池区间**，
// WorkItem 里的 cluster_first / group_first / descriptor_first 就是池内绝对基址；
// 可写状态（selected / header / nf / diag）永远是探针私有缓冲 —— 与「世界状态按帧槽私有」的口径一致。
bool ClusterCutProbe::Dispatch(const ClusterCutProbeItem *items,
                               const uint32_t item_count,
                               const bool camera_mode,
                               const float threshold,
                               const scene::ClusterCameraParams *camera,
                               const uint32_t selected_capacity,
                               const uint32_t nf_stride,
                               hgl::ValueArray<scene::ssbo::ClusterSelectedRow> &rows_out,
                               scene::ssbo::ClusterSelectionHeader &header_out,
                               uint32_t *diag_out,
                               const char *&why,
                               const ClusterCutProbeGenChain *chain)
{
    if (pending_.queue)
    {
        why = "前次探针提交尚未回收";
        MLogErrorF(ECSCull,"[ClusterCutProbe] {}", why);
        return false;
    }
    why = nullptr;
    auto fail = [&why](const char *reason)
    {
        why = reason;
        return false;
    };

    if (!pipeline_ || !pipeline_nf_ || !pipeline_closure_ || !context_)
        return fail("探针未初始化");
    if (!items || item_count == 0 || item_count > kProbeMaxBatchItems)
        return fail("work item 批次非法");
    if (selected_capacity == 0 || nf_stride == 0)
        return fail("selected 容量 / nf_stride 为 0");

    auto *device = context_->GetDevice();
    if (!device)
        return fail("VkDevice 不可用");

    const bool pool_mode = (pool_.addr_meta != 0);
    if (!pool_mode && item_count != 1)
        return fail("探针本地口径只支持单 work item（要跑多几何请设 SetPoolSource）");

    // §4.2h：链式口径下 cut 读的 work item 行带**绝对基址**（生成核从基址池填），
    // 所以必须走真实共享池；宿主自建私有副本（基址恒 0）与它不同口径，直接拒。
    const bool chain_mode = (chain != nullptr);
    const uint32_t dispatch_rows = chain_mode ? chain->work_item_capacity : item_count;
    if (chain_mode)
    {
        if (!camera_mode)
            return fail("GPU 生成链只覆盖相机模式（uniform 模式没有 NF/闭包可门控）");
        if (!chain->gen || chain->work_item_capacity == 0)
            return fail("生成链参数不完整（gen 未准备好或容量为 0）");
        if (!pool_mode)
            return fail("GPU 生成链必须走共享池口径");
        ClusterWorkItemGenStreamDesc gdesc{};
        if (!chain->gen->StreamQuery(chain->slot, gdesc))
            return fail("生成链帧槽未 Prepare");
        if (gdesc.capacity != chain->work_item_capacity)
            return fail("生成链容量与帧槽容量不一致");
    }

    // §4.2g：逐实例 LocalToWorld（可选）。表由调用方在宿主内存给出，探针负责上传，
    // 行号口径与生产一致：`mats[l2w_base_row + work_item.instance_row]`。
    const bool l2w_mode = (pool_.l2w != nullptr);
    uint32_t l2w_capacity = 0;
    if (l2w_mode)
    {
        if (!camera_mode)
            return fail("逐实例 LocalToWorld 只在相机模式下有意义（NF 趟不参与 uniform 模式）");
        if (pool_.l2w_rows <= pool_.l2w_base_row)
            return fail("L2W 表行数不大于基行，没有可用行");
        l2w_capacity = pool_.l2w_rows - pool_.l2w_base_row;
    }

    uint32_t max_cluster = 0;
    uint32_t max_group = 0;
    for (uint32_t i = 0; i < item_count; ++i)
    {
        const scene::ClusterGeometryData *clusters = items[i].clusters;
        if (!clusters)
            return fail("批次里存在空 clusters 引用");

        const uint32_t cluster_count = static_cast<uint32_t>(clusters->metas.GetCount());
        const uint32_t group_count = static_cast<uint32_t>(clusters->groups.GetCount());
        const scene::ssbo::ClusterWorkItem &wi = items[i].work_item;
        if (cluster_count == 0 || group_count == 0)
            return fail("Cluster 数据为空");
        if (wi.cluster_count != cluster_count || wi.group_count != group_count)
            return fail("WorkItem 计数与 Cluster 数据不一致");
        if (group_count > nf_stride)
            return fail("nf_stride 覆盖不了批内最大 group_count");

        if (pool_mode)
        {
            // 区间越界必须在派发前自证：GPU 侧只会静默跳过，对拍就成了假绿
            if (uint64_t(wi.cluster_first) + wi.cluster_count > pool_.meta_capacity)
                return fail("WorkItem cluster 段越出 meta 池容量");
            if (uint64_t(wi.group_first) + wi.group_count > pool_.group_capacity)
                return fail("WorkItem group 段越出 group 池容量");
            if (uint64_t(wi.descriptor_first) + wi.cluster_count > pool_.descriptor_capacity)
                return fail("WorkItem descriptor 段越出描述符池容量");
        }
        else if (wi.cluster_first != 0 || wi.group_first != 0)
        {
            return fail("探针本地口径要求 meta/group 基址为 0");
        }

        if (l2w_mode)
        {
            // 派发前自证：GPU 侧对越界/坏矩阵只会记 diag[2] 并保守细分，对拍就成了假绿
            if (wi.instance_row >= l2w_capacity)
                return fail("WorkItem 的 instance_row 越出 L2W 表");
            const float *m = pool_.l2w + (size_t(pool_.l2w_base_row) + wi.instance_row) * 16u;
            double matrix[16];
            for (int k = 0; k < 16; ++k)
                matrix[k] = double(m[k]);
            scene::ClusterCameraParams matrix_camera = *camera;
            matrix_camera.l2w = matrix;
            if (!matrix_camera.IsValid())
                return fail("L2W 矩阵非有限、非仿射或退化");
        }

        if (cluster_count > max_cluster)
            max_cluster = cluster_count;
        if (group_count > max_group)
            max_group = group_count;
    }

    // §4.2h：派发网格上界在**提交前**核对。链式模式下 x 维按宿主镜像（=预测表）的最大值开，
    // y 维按容量开；两者都不得超出设备 maxComputeWorkGroupCount，否则驱动静默截断 ⇒ 半批。
    // （x 维超出只对不存在的行多跑几个 invocation，核内靠 group_count/cluster_count 收敛，
    //   所以这里只按镜像上界核 y 与 x 的合法性，不为 x 单独放行。）
    {
        const uint32_t limit_x = device->GetPhyDevice()->GetLimits().maxComputeWorkGroupCount[0];
        const uint32_t limit_y = device->GetPhyDevice()->GetLimits().maxComputeWorkGroupCount[1];
        const uint32_t gx_cut = (max_cluster + kProbeLocalSize - 1) / kProbeLocalSize;
        const uint32_t gx_nf = (max_group + kProbeLocalSize - 1) / kProbeLocalSize;
        if (limit_x == 0 || limit_y == 0 || gx_cut == 0 || dispatch_rows == 0
            || gx_cut > limit_x || (camera_mode && gx_nf > limit_x)
            || dispatch_rows > limit_y)
            return fail("派发网格超出设备 maxComputeWorkGroupCount");
    }

    constexpr ::hgl::render::vulkan::BufferUsageFlags kUsage =
        ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;

    ::hgl::render::vulkan::Buffer *buf_work_item = nullptr;
    ::hgl::render::vulkan::Buffer *buf_meta = nullptr;
    ::hgl::render::vulkan::Buffer *buf_group = nullptr;
    ::hgl::render::vulkan::Buffer *buf_selected = nullptr;
    ::hgl::render::vulkan::Buffer *buf_header = nullptr;
    ::hgl::render::vulkan::Buffer *buf_nf = nullptr;
    ::hgl::render::vulkan::Buffer *buf_diag = nullptr;
    ::hgl::render::vulkan::Buffer *buf_l2w = nullptr;
    ::hgl::render::vulkan::Buffer *buf_params = nullptr;
    BufferHandle h_work_item, h_meta, h_group, h_selected, h_header, h_nf, h_diag, h_l2w, h_params;

    auto cleanup = [&]()
    {
        if (buffer_manager_)
        {
            buffer_manager_->ReleaseByHandle((buf_work_item)->GetHandle(), (buf_work_item)->GetBufferKind(), "cluster-cut");
            buffer_manager_->ReleaseByHandle((buf_meta)->GetHandle(), (buf_meta)->GetBufferKind(), "cluster-cut");
            buffer_manager_->ReleaseByHandle((buf_group)->GetHandle(), (buf_group)->GetBufferKind(), "cluster-cut");
            buffer_manager_->ReleaseByHandle((buf_selected)->GetHandle(), (buf_selected)->GetBufferKind(), "cluster-cut");
            buffer_manager_->ReleaseByHandle((buf_header)->GetHandle(), (buf_header)->GetBufferKind(), "cluster-cut");
            buffer_manager_->ReleaseByHandle((buf_nf)->GetHandle(), (buf_nf)->GetBufferKind(), "cluster-cut");
            buffer_manager_->ReleaseByHandle((buf_diag)->GetHandle(), (buf_diag)->GetBufferKind(), "cluster-cut");
            buffer_manager_->ReleaseByHandle((buf_l2w)->GetHandle(), (buf_l2w)->GetBufferKind(), "cluster-cut");
            buffer_manager_->ReleaseByHandle((buf_params)->GetHandle(), (buf_params)->GetBufferKind(), "cluster-cut");
        }
        else
        {
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_work_item);
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_meta);
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_group);
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_selected);
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_header);
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_nf);
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_diag);
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_l2w);
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_params);
        }
    };

    scene::ssbo::ClusterSelectionHeader header{};   // 全 0：计数 0、无溢出、stage=Idle

    // NF / diag 上传全 0：diag 靠 atomicAdd 累加，初值必须是 0；NF 全 0 只是防御性清零
    // §4.2h：链式模式下 NF 条带按**容量**行数开（活行数宿主提交前未知）
    const size_t nf_bytes = sizeof(uint32_t) * size_t(nf_stride) * size_t(dispatch_rows);
    hgl::ValueArray<uint32_t> nf_init;
    nf_init.Resize(int(nf_bytes / sizeof(uint32_t)));
    std::memset(nf_init.GetData(), 0, nf_bytes);
    uint32_t diag_init[kProbeDiagWords] = { 0, 0, 0, 0 };

    if (!chain_mode)
    {
        // 宿主喂表口径（W5 及以前的行为，逐字节不变）
        hgl::ValueArray<scene::ssbo::ClusterWorkItem> work_items;
        work_items.Resize(int(item_count));
        for (uint32_t i = 0; i < item_count; ++i)
            work_items[int(i)] = items[i].work_item;

        buf_work_item = device->CreateBuffer(kUsage,
                                             sizeof(scene::ssbo::ClusterWorkItem) * item_count,
                                             work_items.GetData(), ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
    }
    buf_selected = device->CreateBuffer(kUsage, sizeof(scene::ssbo::ClusterSelectedRow) * selected_capacity,
                                        nullptr, ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
    buf_header = device->CreateBuffer(kUsage, sizeof(scene::ssbo::ClusterSelectionHeader),
                                      &header, ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
    buf_nf = device->CreateBuffer(kUsage, nf_bytes, nf_init.GetData(), ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
    buf_diag = device->CreateBuffer(kUsage, sizeof(diag_init), diag_init, ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);

    if ((!chain_mode && !buf_work_item) || !buf_selected || !buf_header || !buf_nf || !buf_diag)
    {
        cleanup();
        return fail("探针缓冲创建失败");
    }

    if (!chain_mode)
        h_work_item = buffer_manager_->RegisterDeviceBuffer(buf_work_item);
    h_selected = buffer_manager_->RegisterDeviceBuffer(buf_selected);
    h_header = buffer_manager_->RegisterDeviceBuffer(buf_header);
    h_nf = buffer_manager_->RegisterDeviceBuffer(buf_nf);
    h_diag = buffer_manager_->RegisterDeviceBuffer(buf_diag);
    if ((!chain_mode && !h_work_item.IsValid()) || !h_selected.IsValid() || !h_header.IsValid()
        || !h_nf.IsValid() || !h_diag.IsValid())
    {
        cleanup();
        return fail("探针缓冲登记失败");
    }

    scene::ssbo::ClusterCutParams pc{};
    if (chain_mode)
    {
        // §4.2h：work item 表与计数表都来自生成核的帧槽（探针不拥有、也不上传）
        ClusterWorkItemGenStreamDesc gdesc{};
        if (!chain->gen->StreamQuery(chain->slot, gdesc))
        {
            cleanup();
            return fail("生成链帧槽地址查询失败");
        }
        pc.addr_work_item = gdesc.addr_emitted;
        pc.addr_wi_count = gdesc.addr_count;
    }
    else
    {
        pc.addr_work_item = buffer_manager_->GetDeviceBufferAddressAligned16(h_work_item).Resolve();
        pc.addr_wi_count = 0;   // 0 ⇒ 核内门控关闭，按 pc.work_item_count 全行有效（W5 行为）
    }
    pc.addr_selected = buffer_manager_->GetDeviceBufferAddressAligned16(h_selected).Resolve();
    pc.addr_header = buffer_manager_->GetDeviceBufferAddressAligned16(h_header).Resolve();
    pc.addr_nf = buffer_manager_->GetDeviceBufferAddressAligned16(h_nf).Resolve();
    pc.addr_diag = buffer_manager_->GetDeviceBufferAddressAligned16(h_diag).Resolve();

    if (pool_mode)
    {
        // 真实共享池：三表基址来自 GlobalAddresses，行偏移来自 VKGeometry 的 C1 上传结果
        pc.addr_meta = pool_.addr_meta;
        pc.addr_group = pool_.addr_group;
        pc.addr_descriptor = pool_.addr_descriptor;
    }
    else
    {
        // 探针本地口径（C3b-2）：自建单几何私有副本，基址恒 0
        const scene::ClusterGeometryData &c0 = *items[0].clusters;
        buf_meta = device->CreateBuffer(kUsage, sizeof(scene::ssbo::ClusterMetaRow) * max_cluster,
                                        c0.metas.GetData(), ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
        buf_group = device->CreateBuffer(kUsage, sizeof(scene::ssbo::ClusterGroupRow) * max_group,
                                         c0.groups.GetData(), ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
        if (!buf_meta || !buf_group)
        {
            cleanup();
            return fail("探针几何缓冲创建失败");
        }
        h_meta = buffer_manager_->RegisterDeviceBuffer(buf_meta);
        h_group = buffer_manager_->RegisterDeviceBuffer(buf_group);
        if (!h_meta.IsValid() || !h_group.IsValid())
        {
            cleanup();
            return fail("探针几何缓冲登记失败");
        }
        pc.addr_meta = buffer_manager_->GetDeviceBufferAddressAligned16(h_meta).Resolve();
        pc.addr_group = buffer_manager_->GetDeviceBufferAddressAligned16(h_group).Resolve();
        pc.addr_descriptor = 0;
    }

    if (l2w_mode)
    {
        // 整表上传（含 base_row 之前的保留行）：GPU 只按 `base_row + instance_row` 取用，
        // 保留行让偏移量算错时立刻表现为「读到别的实例」而不是「读到 0 行」
        buf_l2w = device->CreateBuffer(kUsage, sizeof(float) * 16u * pool_.l2w_rows, pool_.l2w,
                                       ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
        if (buf_l2w)
        {
            h_l2w = buffer_manager_->RegisterDeviceBuffer(buf_l2w);
            if (!h_l2w.IsValid())
            {
                cleanup();
                return fail("l2w 缓冲登记失败");
            }
            pc.addr_l2w = buffer_manager_->GetDeviceBufferAddressAligned16(h_l2w).Resolve();
            pc.l2w_base_row = pool_.l2w_base_row;
            pc.l2w_capacity = l2w_capacity;
        }
    }

    if (!buf_selected || !buf_header || !buf_nf || !buf_diag
        || (chain_mode ? (pc.addr_work_item == 0 || pc.addr_wi_count == 0)
                       : (buf_work_item == nullptr))
        || (l2w_mode && (buf_l2w == nullptr || pc.addr_l2w == 0))
        || (pool_mode ? (pc.addr_group == 0 || pc.addr_descriptor == 0)
                      : (buf_meta == nullptr || buf_group == nullptr)))
    {
        cleanup();
        return fail("探针缓冲创建失败 / 池地址不完整");
    }

    // 一字段两用：uniform 模式 = 误差阈值；相机模式 = 像素阈值（调用方已按模式传值）
    std::memcpy(&pc.threshold_bits, &threshold, sizeof(uint32_t));
    pc.selected_capacity = selected_capacity;
    pc.mode_flags = camera_mode ? kPushModeCamera : 0u;
    if (l2w_mode)
        pc.mode_flags |= kPushModeL2W;   // §4.2g：NF 改用逐实例矩阵
    // §4.2h：链式模式下这是**容量**上界，活行由 addr_wi_count 门控；宿主喂表时等于行数
    pc.work_item_count = dispatch_rows;
    pc.nf_stride = nf_stride;

    if (camera_mode)
    {
        // 相机参数按 float 下发（GPU 侧 uintBitsToFloat 还原）；CPU oracle 用同源 float 化参数
        pc.near_plane_bits = FloatBits(static_cast<float>(camera->near_plane));
        pc.eye_x_bits = FloatBits(static_cast<float>(camera->eye[0]));
        pc.eye_y_bits = FloatBits(static_cast<float>(camera->eye[1]));
        pc.eye_z_bits = FloatBits(static_cast<float>(camera->eye[2]));
        pc.view_scale_bits = FloatBits(static_cast<float>(camera->scale));
        pc.forward_x_bits = FloatBits(static_cast<float>(camera->forward[0]));
        pc.forward_y_bits = FloatBits(static_cast<float>(camera->forward[1]));
        pc.forward_z_bits = FloatBits(static_cast<float>(camera->forward[2]));
    }

    buf_params = device->CreateBuffer(kUsage, sizeof(pc), &pc, ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
    if (!buf_params)
    {
        cleanup();
        return fail("选择参数缓冲创建失败");
    }
    h_params = buffer_manager_->RegisterDeviceBuffer(buf_params);
    if (!h_params.IsValid())
    {
        cleanup();
        return fail("选择参数缓冲登记失败");
    }
    const uint64_t addr_params = buffer_manager_->GetDeviceBufferAddressAligned16(h_params).Resolve();
    if (addr_params == 0)
    {
        cleanup();
        return fail("选择参数缓冲地址无效");
    }

    // ── 记录 + 提交 + 等待 ──
    ::hgl::render::vulkan::Queue *queue = device->CreateQueue("ClusterCutProbe.Queue", 1);
    if (!queue)
    {
        cleanup();
        return fail("队列创建失败");
    }

    bool submitted = false;
    {
        // §83.4：探针自建引擎 compute 命令缓冲（AutoDelete 持有；保留路径 Finish 交 pending_）。
        hgl::AutoDelete<::hgl::render::vulkan::CommandBuffer> cb_holder(device->CreateComputeCommandBuffer("ClusterCutProbe.Cmd"));
        ::hgl::render::vulkan::CommandBuffer *cb = cb_holder;
        if (!cb)
        {
            delete queue;
            cleanup();
            return fail("命令缓冲分配失败");
        }

        if (!cb->Begin())
        {
            delete queue;
            cleanup();
            return fail("vkBeginCommandBuffer 失败");
        }

        // 相机模式：NF → 闭包 → cut，三趟同一个命令缓冲，中间用全局 compute 屏障隔开（§4.2f）
        auto compute_barrier = [cb]()
        {
            cb->MemoryBarrier2(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                               VK_ACCESS_2_SHADER_WRITE_BIT,
                               VK_ACCESS_2_SHADER_READ_BIT);
        };

        // R1-F：探针私有缓冲必须在任何管线/派发（含链式生成核）之前取得必需持有；
        // 任一失败则终止本命令缓冲，不提交半套结果。
        auto record_probe_use = [&](const BufferHandle &handle, ::hgl::render::vulkan::ResourceUsage usage) -> bool
        {
            if (RequireComputeUse(cb, buffer_manager_, handle, usage).Ok())
                return true;
            cb->End();
            delete queue;
            cleanup();
            return false;
        };
        if (!record_probe_use(h_selected, ::hgl::render::vulkan::ResourceUsage::Write)
            || !record_probe_use(h_header, ::hgl::render::vulkan::ResourceUsage::Write)
            || !record_probe_use(h_nf, ::hgl::render::vulkan::ResourceUsage::Write)
            || !record_probe_use(h_diag, ::hgl::render::vulkan::ResourceUsage::Write)
            || !record_probe_use(h_params, ::hgl::render::vulkan::ResourceUsage::Read)
            || !record_probe_use(h_l2w, ::hgl::render::vulkan::ResourceUsage::Read)
            || !record_probe_use(h_meta, ::hgl::render::vulkan::ResourceUsage::Read)
            || !record_probe_use(h_group, ::hgl::render::vulkan::ResourceUsage::Read))
            return fail("探针资源用途登记失败");
        if (!chain_mode && h_work_item.IsValid()
            && !record_probe_use(h_work_item, ::hgl::render::vulkan::ResourceUsage::Read))
            return fail("探针资源用途登记失败");
        if (!chain_mode && !h_work_item.IsValid())
            (void)RecordComputeUse(cb, buffer_manager_, h_work_item, ::hgl::render::vulkan::ResourceUsage::Read);

        // 网格 x 维取批内最大 group / cluster 数；各项靠自己的 group_count/cluster_count 收敛
        // §4.2h：链式模式下先录生成核派发，再一道 compute 屏障，消费者才允许读发射表；
        //        y 维（work item 行）按容量开，活行靠 addr_wi_count 门控收敛。
        if (chain_mode)
        {
            if (!chain->gen->StreamRecord(chain->slot, cb))
            {
                cb->End();
                delete queue;
                cleanup();
                return fail("生成核派发录制失败");
            }
            compute_barrier();
        }

        // C03：登记要派发的核的管线本体 Read 用途；失败必须放弃本次提交。
        auto record_pipeline = [&](const PipelineHandle &handle, const char *what) -> bool
        {
            if (detail::RecordPipelineReadUse(cb, handle, what))
                return true;

            cb->End();
            delete queue;
            cleanup();
            (void)fail(what);
            return false;
        };

        if (camera_mode)
        {
            if (!record_pipeline(pipeline_nf_handle_, "cluster-cut.probe-nf"))
                return false;

            cb->BindPipeline(pipeline_nf_);
            vkCmdPushConstants(static_cast<VkCommandBuffer>(*cb), pipeline_nf_->GetPipelineLayout(),
                               VK_SHADER_STAGE_COMPUTE_BIT, 0, kProbePushBytes, &addr_params);
            cb->Dispatch((max_group + kProbeLocalSize - 1) / kProbeLocalSize, dispatch_rows, 1);

            compute_barrier();

            if (!record_pipeline(pipeline_closure_handle_, "cluster-cut.probe-closure"))
                return false;

            cb->BindPipeline(pipeline_closure_);
            vkCmdPushConstants(static_cast<VkCommandBuffer>(*cb), pipeline_closure_->GetPipelineLayout(),
                               VK_SHADER_STAGE_COMPUTE_BIT, 0, kProbePushBytes, &addr_params);
            cb->Dispatch(dispatch_rows, 1, 1);

            compute_barrier();
        }

        if (!record_pipeline(pipeline_handle_, "cluster-cut.probe"))
            return false;

        cb->BindPipeline(pipeline_);
        vkCmdPushConstants(static_cast<VkCommandBuffer>(*cb), pipeline_->GetPipelineLayout(),
                           VK_SHADER_STAGE_COMPUTE_BIT, 0, kProbePushBytes, &addr_params);
        cb->Dispatch((max_cluster + kProbeLocalSize - 1) / kProbeLocalSize, dispatch_rows, 1);

        if (!cb->End())
        {
            if (chain_mode)
                chain->gen->StreamCancel(chain->slot);
            delete queue;
            cleanup();
            return fail("vkEndCommandBuffer 失败");
        }

        // §83.4：两条路径都走 wrapper 提交并取四态结果。链式由生成核帧槽持 token；
        // 非链式探针自持 token（pending_.token）。
        const ::hgl::render::vulkan::SubmitResult sr = chain_mode
            ? chain->gen->StreamSubmit(chain->slot, *queue, cb, nullptr, 0, nullptr, 0)
            : queue->SubmitDetailed(cb, nullptr, 0, nullptr, 0);
        submitted = sr.IsSubmitted();
        if (submitted && !chain_mode)
            pending_.token = sr.token;
        if (!submitted && chain_mode && sr.IsDeterministicNotSubmitted())
            chain->gen->StreamCancel(chain->slot);

        // PossiblyIssued（含 Failed/Unknown）且未证明完成 ⇒ 保留队列与 CB，绝不在飞销毁。
        const bool retain = sr.IsPossiblyIssued() &&
            (!submitted || !queue->WaitLastSubmitFence() ||
             (chain_mode && !chain->gen->StreamTryRetire(chain->slot, *queue)));
        if (retain)
        {
            pending_.queue = queue;
            pending_.work_item = buf_work_item;
            pending_.meta = buf_meta;
            pending_.group = buf_group;
            pending_.selected = buf_selected;
            pending_.header = buf_header;
            pending_.nf = buf_nf;
            pending_.diag = buf_diag;
            pending_.l2w = buf_l2w;
            pending_.params = buf_params;
            pending_.work_item_handle = h_work_item;
            pending_.meta_handle = h_meta;
            pending_.group_handle = h_group;
            pending_.selected_handle = h_selected;
            pending_.header_handle = h_header;
            pending_.nf_handle = h_nf;
            pending_.diag_handle = h_diag;
            pending_.l2w_handle = h_l2w;
            pending_.params_handle = h_params;
            pending_.cmd = cb_holder.Finish();
            pending_.slot = chain_mode ? chain->slot : 0;
            pending_.chain = chain_mode;
            return fail(submitted ? "compute 完成无法证明，保留队列和缓冲"
                                  : "compute 提交结果不确定，保留队列和缓冲");
        }

        // 成功路径：非链式探针自持 token，收敛用途集并确认重置后由 AutoDelete 安全销毁 CB
        //（链式已由 StreamTryRetire 收敛整张用途集）。
        if (submitted && !chain_mode)
        {
            SettleComputeSubmission(cb, queue, pending_.token, false);
            cb->ConfirmUseReset("probe-dispatch");
        }
    }

    delete queue;

    if (!submitted)
    {
        cleanup();
        return fail("compute 提交或 fence 等待失败");
    }

    // ── 回读 ──
    const auto *gpu_header = static_cast<const scene::ssbo::ClusterSelectionHeader *>(
        buffer_manager_->MapDeviceBuffer(h_header, 0, sizeof(scene::ssbo::ClusterSelectionHeader)).Resolve());
    if (!gpu_header)
    {
        cleanup();
        return fail("header 映射失败");
    }

    header_out = *gpu_header;
    buffer_manager_->UnmapDeviceBuffer(h_header);

    const uint32_t gpu_count = (header_out.selected_count < selected_capacity)
        ? header_out.selected_count : selected_capacity;

    rows_out.Resize(int(selected_capacity));
    if (gpu_count != 0)
    {
        const auto *mapped = static_cast<const scene::ssbo::ClusterSelectedRow *>(
            buffer_manager_->MapDeviceBuffer(h_selected, 0, sizeof(scene::ssbo::ClusterSelectedRow) * gpu_count).Resolve());
        if (!mapped)
        {
            cleanup();
            return fail("selected 映射失败");
        }
        std::memcpy(rows_out.GetData(), mapped, sizeof(scene::ssbo::ClusterSelectedRow) * gpu_count);
        buffer_manager_->UnmapDeviceBuffer(h_selected);
    }

    // diag 只在相机模式下有意义（uniform 模式不跑 NF/闭包两趟）
    if (diag_out)
    {
        for (uint32_t i = 0; i < kProbeDiagWords; ++i)
            diag_out[i] = 0;
    }
    if (camera_mode && diag_out)
    {
        const auto *diag = static_cast<const uint32_t *>(buffer_manager_->MapDeviceBuffer(h_diag, 0, sizeof(uint32_t) * kProbeDiagWords).Resolve());
        if (!diag)
        {
            cleanup();
            return fail("diag 映射失败");
        }
        std::memcpy(diag_out, diag, sizeof(uint32_t) * kProbeDiagWords);
        buffer_manager_->UnmapDeviceBuffer(h_diag);
    }

    cleanup();
    return true;
}

// ── 单 work item：GPU 跑一趟/三趟，回读后与 CPU 参考 cut 对拍 ──
bool ClusterCutProbe::RunGpu(const scene::ClusterGeometryData &clusters,
                             const scene::ssbo::ClusterWorkItem &work_item,
                             const uint32_t capacity,
                             const hgl::ValueArray<scene::ssbo::ClusterSelectedRow> &ref_rows,
                             const bool camera_mode,
                             const float threshold,
                             const scene::ClusterCameraParams *camera,
                             ClusterCutProbeResult &result)
{
    const ClusterCutProbeItem item{ &clusters, work_item };

    hgl::ValueArray<scene::ssbo::ClusterSelectedRow> gpu_rows;
    scene::ssbo::ClusterSelectionHeader read_header{};
    uint32_t read_diag[kProbeDiagWords] = { 0, 0, 0, 0 };
    const char *why = nullptr;

    // NF 条带按 work item 分条，条长 = 几何的 group 数（§4.2f：nf[wi*nf_stride + g_local]）
    if (!Dispatch(&item, 1, camera_mode, threshold, camera, capacity,
                  static_cast<uint32_t>(clusters.groups.GetCount()),
                  gpu_rows, read_header, read_diag, why))
    {
        result.error = why ? why : "GPU 派发失败";
        MLogErrorF(ECSCull,"[ClusterCutProbe] {}", result.error);
        return false;
    }

    result.ran = true;
    result.gpu_selected = read_header.selected_count;
    result.gpu_overflow = read_header.overflow_flags;

    const uint32_t gpu_count = (read_header.selected_count < capacity)
        ? read_header.selected_count : capacity;

    const scene::ClusterCutParityReport parity =
        scene::CompareClusterCutSets(gpu_rows.GetData(), gpu_count, ref_rows.GetData(), result.cpu_selected);

    result.equal = parity.equal;
    result.missing = parity.missing;
    result.extra = parity.extra;
    result.descriptor_mismatch = parity.descriptor_mismatch;

    if (camera_mode)
    {
        result.gpu_closure_flips = read_diag[0];
        result.gpu_diag_illegal = read_diag[1] + read_diag[2];

        // diag[1]/diag[2] 非 0 说明 GPU 侧遇到非有限误差球或越界索引：属实现缺陷，不作对拍
        if (read_diag[1] != 0 || read_diag[2] != 0)
        {
            result.error = "GPU 报出非法误差球或越界索引";
            MLogErrorF(ECSCull,"[ClusterCutProbe] diag: illegal_balls={} out_of_range={}（必须为 0）",
                      read_diag[1], read_diag[2]);
            return false;
        }

        // 闭包是 cut 的前置条件，GPU 与 CPU 必须翻转同样次数（§4.2f 验收项）
        if (read_diag[0] != result.closure_flips)
        {
            result.error = "GPU 闭包翻转次数与 CPU 参考不一致";
            MLogErrorF(ECSCull,"[ClusterCutProbe] 闭包不一致：cpu={} gpu={}",
                      result.closure_flips, read_diag[0]);
            return false;
        }
    }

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
        MLogErrorF(ECSCull,"[ClusterCutProbe] 不一致：missing={} extra={} descriptor_mismatch={}（cpu={} gpu={}）",
                  parity.missing, parity.extra, parity.descriptor_mismatch,
                  result.cpu_selected, result.gpu_selected);
        return false;
    }

    return true;
}

// ── C3-3：多 Geometry 同批（共享池非零基址），逐项对拍 + 串扰自证 ──
// 统一阈值与相机口径两条模式共用同一段：CPU 侧按项算参考集，GPU 侧一次派发全批。
bool ClusterCutProbe::RunBatchCommon(const hgl::ValueArray<ClusterCutProbeItem> &items,
                                     const bool camera_mode,
                                     const float threshold,
                                     const scene::ClusterCameraParams *camera,
                                     ClusterCutProbeBatch &batch,
                                     const ClusterCutProbeGenChain *chain)
{
    batch = ClusterCutProbeBatch{};

    auto reject = [&batch](const char *why)
    {
        batch.error = why;
        MLogErrorF(ECSCull,"[ClusterCutProbe] 批次失败：{}", why);
        return false;
    };

    if (pending_.queue)
        return reject("前次探针提交尚未回收");
    const uint32_t item_count = static_cast<uint32_t>(items.GetCount());
    if (item_count < 2 || item_count > kProbeMaxBatchItems)
        return reject("批次项数非法（多几何对拍至少 2 项）");
    if (pool_.addr_meta == 0)
        return reject("多几何批次必须走真实共享池（先 SetPoolSource）");
    if (camera_mode && (!camera || !camera->IsValid()))
        return reject("相机参数无效");
    if (camera_mode && camera->l2w != nullptr && pool_.l2w == nullptr)
        return reject("给了逐实例矩阵但探针未设 L2W 表（GPU 读不到，两侧口径会分叉）");

    // 与单几何相机口径一致：输入 float 化，GPU(float) 与 CPU(double) 才可逐 ID 相比
    scene::ClusterCameraParams p{};
    if (camera_mode)
    {
        p = *camera;
        p.l2w = nullptr;   // 矩阵是**逐项**口径（§4.2g），批级副本不许带表指针
        p.eye[0] = double(float(camera->eye[0]));
        p.eye[1] = double(float(camera->eye[1]));
        p.eye[2] = double(float(camera->eye[2]));
        p.forward[0] = double(float(camera->forward[0]));
        p.forward[1] = double(float(camera->forward[1]));
        p.forward[2] = double(float(camera->forward[2]));
        p.scale = double(float(camera->scale));
        p.near_plane = double(float(camera->near_plane));
        p.pixel_threshold = threshold;   // 阈值整批共用（push 常量是批口径）
    }

    // ── 第一遍：身份唯一性 + 容量/条带上界 ──
    uint32_t nf_stride = 0;
    uint32_t capacity = 0;
    uint32_t max_cluster = 0;
    hgl::ValueArray<uint32_t> cluster_counts;
    cluster_counts.Resize(int(item_count));

    for (uint32_t i = 0; i < item_count; ++i)
    {
        const scene::ClusterGeometryData *clusters = items[int(i)].clusters;
        if (!clusters)
            return reject("批次里存在空 clusters 引用");

        const scene::ssbo::ClusterWorkItem &wi = items[int(i)].work_item;
        // (instance_row, part_row) 是划分 GPU 命中行的唯一依据，批内必须互不相同
        for (uint32_t j = 0; j < i; ++j)
        {
            const scene::ssbo::ClusterWorkItem &other = items[int(j)].work_item;
            if (wi.instance_row == other.instance_row && wi.part_row == other.part_row)
                return reject("批内 instance_row/part_row 重复，无法划分");
        }

        const uint32_t cluster_count = static_cast<uint32_t>(clusters->metas.GetCount());
        const uint32_t group_count = static_cast<uint32_t>(clusters->groups.GetCount());
        if (cluster_count == 0 || group_count == 0)
            return reject("Cluster 数据为空");
        if (wi.cluster_count != cluster_count || wi.group_count != group_count)
            return reject("WorkItem 计数与 Cluster 数据不一致");
        // px 由 work item 的 16.16 字段携带（GPU 逐位解码）；0 表示该用例无判定意义
        if (camera_mode && wi.view_error_scale == 0)
            return reject("WorkItem 的 16.16 像素误差为 0");

        cluster_counts[int(i)] = cluster_count;
        if (group_count > nf_stride)
            nf_stride = group_count;
        capacity += cluster_count;   // 最坏情况：整段 DAG 都被选中
    }

    // ── 第二遍：逐项 CPU 参考 cut（每项在 ref_rows 里占自己的一段）──
    hgl::ValueArray<uint32_t> ref_base;
    ref_base.Resize(int(item_count));
    hgl::ValueArray<scene::ssbo::ClusterSelectedRow> ref_rows;
    ref_rows.Resize(int(capacity));

    for (uint32_t i = 0; i < item_count; ++i)
    {
        ref_base[int(i)] = (i == 0) ? 0u : (ref_base[int(i - 1)] + cluster_counts[int(i - 1)]);

        const scene::ssbo::ClusterWorkItem &wi = items[int(i)].work_item;

        scene::ClusterCutStats ref_stats;
        scene::ClusterAbiResult ref;
        double margin = 1.0;
        uint32_t margin_group = 0xFFFFFFFFu;   ///< 相机模式：触发最小余量的组

        if (camera_mode)
        {
            // 令 CPU 的 px 与 GPU 解出的 `float(view_error_scale)/65536` 逐位相同：
            // 取 proj11 = ±1、viewport_height = 2q ⇒ PixelScale() = q（2 的幂运算，double 精确）
            const double q = double(float(wi.view_error_scale)) / 65536.0;
            scene::ClusterCameraParams pi = p;
            pi.ortho = (wi.flags & scene::ssbo::kClusterWorkItemFlagOrtho) != 0u;
            pi.proj11 = (camera->proj11 >= 0.0) ? 1.0 : -1.0;
            pi.viewport_height = 2.0 * q;

            // §4.2g：本项实例的矩阵行（float→double 只是精确加宽，与上传给 GPU 同源同值）
            double l2w_row[16];
            if (pool_.l2w != nullptr)
            {
                const float *m = pool_.l2w + (size_t(pool_.l2w_base_row) + wi.instance_row) * 16u;
                for (int k = 0; k < 16; ++k)
                    l2w_row[k] = double(m[k]);
                pi.l2w = l2w_row;
            }
            if (!pi.IsValid())
                return reject("归一化后的相机参数无效");

            // 可比性门槛（§4.2f）：贴边用例不许当对拍
            margin = scene::ClusterCameraDecisionMargin(*items[int(i)].clusters, pi, &margin_group);
            if (margin < 0.0)
                return reject("误差球字段非法，无法评估可比性");
            if (margin < ClusterCutProbeResult::kMinDecisionMargin)
                return reject("某项判定余量过小，CPU/GPU 结果不可比（换相机或阈值）");

            ref = scene::BuildClusterCameraCut(
                *items[int(i)].clusters, pi, wi, cluster_counts[int(i)],
                ref_rows.GetData() + ref_base[int(i)], ref_stats);
            if (!ref.ok)
                return reject(ref.error ? ref.error : "相机参考 cut 失败");
        }
        else
        {
            ref = scene::BuildClusterReferenceCut(
                *items[int(i)].clusters, threshold, wi, cluster_counts[int(i)],
                ref_rows.GetData() + ref_base[int(i)], ref_stats);
            if (!ref.ok)
                return reject(ref.error ? ref.error : "统一阈值参考 cut 失败");
        }

        ClusterCutProbeResult *one = batch.items.Add();
        one->camera_mode = camera_mode;
        one->ran = true;
        one->decision_margin = margin;
        one->margin_group = margin_group;   ///< 统一阈值模式不评估余量，保持哨兵
        one->cpu_selected = ref_stats.selected_clusters;
        one->cpu_triangles = ref_stats.selected_triangles;
        one->cpu_valid = ref_stats.valid;
        one->closure_flips = ref_stats.closure_flips;
        one->tri_leaf = ref_stats.tri_leaf;
        one->tri_lowest = ref_stats.tri_lowest;
        one->hole_leaves = ref_stats.hole_leaves;
        one->duplicate_leaves = ref_stats.duplicate_leaves;
        one->substitute_mismatches = ref_stats.substitute_mismatches;
        one->capacity = cluster_counts[int(i)];
    }

    batch.item_count = item_count;
    batch.capacity = capacity;

    hgl::ValueArray<scene::ssbo::ClusterSelectedRow> gpu_rows;
    scene::ssbo::ClusterSelectionHeader read_header{};
    uint32_t read_diag[kProbeDiagWords] = { 0, 0, 0, 0 };
    const char *why = nullptr;

    // 相机与像素阈值整批共用（push 是批口径）；逐项差异只在 WorkItem（基址/instance/px/Ortho 位）
    // §4.2h：`chain` 非空 ⇒ 派发段先录生成核再录 NF/闭包/cut，selected 容量按活行上界（链式
    // 口径下活行 ⊆ items，故 Σ cluster_count 仍是安全上界），NF 条带按容量行数开（在 Dispatch 内）。
    if (!Dispatch(items.GetData(), item_count, camera_mode, threshold, camera_mode ? &p : nullptr,
                  capacity, nf_stride, gpu_rows, read_header, read_diag, why, chain))
        return reject(why ? why : "GPU 派发失败");

    batch.ran = true;
    batch.gpu_total = read_header.selected_count;
    batch.gpu_overflow = read_header.overflow_flags;
    batch.gpu_closure_flips = read_diag[0];
    batch.diag_illegal = read_diag[1] + read_diag[2];

    if (read_diag[1] != 0 || read_diag[2] != 0)
        return reject("GPU 报出非法误差球或越界索引");

    const uint32_t gpu_count = (read_header.selected_count < capacity)
        ? read_header.selected_count : capacity;

    // ── 划分：每条 GPU 命中行必须唯一落到一个 work item（按 instance_row/part_row）──
    hgl::ValueArray<scene::ssbo::ClusterSelectedRow> part;
    part.Resize(int(gpu_count ? gpu_count : 1));
    hgl::ValueArray<uint8_t> seen;

    for (uint32_t i = 0; i < item_count; ++i)
    {
        const scene::ssbo::ClusterWorkItem &wi = items[int(i)].work_item;
        uint32_t n = 0;
        for (uint32_t r = 0; r < gpu_count; ++r)
        {
            if (gpu_rows[int(r)].instance_row == wi.instance_row
                && gpu_rows[int(r)].part_row == wi.part_row)
            {
                part[int(n)] = gpu_rows[int(r)];
                ++n;
            }
        }
        batch.partition_sum += n;

        ClusterCutProbeResult &one = batch.items[int(i)];
        const scene::ClusterCutParityReport parity = scene::CompareClusterCutSets(
            part.GetData(), n, ref_rows.GetData() + ref_base[int(i)], one.cpu_selected);
        one.gpu_selected = n;
        one.equal = parity.equal;
        one.missing = parity.missing;
        one.extra = parity.extra;
        one.descriptor_mismatch = parity.descriptor_mismatch;

        // 重复项自证：同一 cluster_index 在批内只能出现一次
        seen.Resize(int(wi.cluster_count));
        std::memset(seen.GetData(), 0, sizeof(uint8_t) * wi.cluster_count);
        for (uint32_t r = 0; r < n; ++r)
        {
            const uint32_t idx = part[int(r)].cluster_index;
            if (idx >= wi.cluster_count)
            {
                ++batch.duplicate_rows;   // 越界项同样按异常计入
                continue;
            }
            if (seen[int(idx)] != 0)
                ++batch.duplicate_rows;
            seen[int(idx)] = 1;
        }
    }

    // 外来行（instance_row/part_row 不属于任何 work item）⇒ 读到了别人的区间
    for (uint32_t r = 0; r < gpu_count; ++r)
    {
        bool owned = false;
        for (uint32_t i = 0; i < item_count && !owned; ++i)
        {
            const scene::ssbo::ClusterWorkItem &wi = items[int(i)].work_item;
            owned = (gpu_rows[int(r)].instance_row == wi.instance_row
                     && gpu_rows[int(r)].part_row == wi.part_row);
        }
        if (!owned)
            ++batch.foreign_rows;
    }

    // 批级闭包：GPU 总翻转次数必须等于各项 CPU 之和
    uint32_t cpu_flips = 0;
    for (uint32_t i = 0; i < item_count; ++i)
        cpu_flips += batch.items[int(i)].closure_flips;
    if (read_diag[0] != cpu_flips)
        return reject("GPU 闭包翻转次数与 CPU 各项之和不一致");

    if (read_header.overflow_flags != 0)
        return reject("Selected 表溢出（capacity 不足）");
    if (batch.partition_sum != gpu_count || batch.foreign_rows != 0)
        return reject("selected 行无法按 work item 完整划分（存在串扰）");
    if (batch.duplicate_rows != 0)
        return reject("同一 cluster 在批内重复选中");

    batch.equal = true;
    for (uint32_t i = 0; i < item_count; ++i)
    {
        if (batch.items[int(i)].equal)
            continue;
        batch.equal = false;
        batch.items[int(i)].error = "该项 GPU 选中集合与 CPU 参考不一致";
        batch.error = batch.items[int(i)].error;
        return false;
    }

    return true;
}

bool ClusterCutProbe::RunCameraBatch(const hgl::ValueArray<ClusterCutProbeItem> &items,
                                     const scene::ClusterCameraParams &camera,
                                     ClusterCutProbeBatch &batch)
{
    return RunBatchCommon(items, true, camera.pixel_threshold, &camera, batch);
}

bool ClusterCutProbe::RunUniformBatch(const hgl::ValueArray<ClusterCutProbeItem> &items,
                                      const float threshold,
                                      ClusterCutProbeBatch &batch)
{
    return RunBatchCommon(items, false, threshold, nullptr, batch);
}

bool ClusterCutProbe::RunGpuGenChain(ClusterWorkItemGen &gen,
                                     const uint32_t slot,
                                     const hgl::ValueArray<ClusterCutProbeItem> &items,
                                     const scene::ClusterCameraParams &camera,
                                     const uint32_t work_item_capacity,
                                     ClusterCutProbeBatch &batch)
{
    batch = ClusterCutProbeBatch{};

    auto reject = [&batch](const char *why)
    {
        batch.error = why;
        MLogErrorF(ECSCull,"[ClusterCutProbe] 生成链失败：{}", why);
        return false;
    };

    if (pending_.queue)
        return reject("前次探针提交尚未回收");
    const uint32_t item_count = static_cast<uint32_t>(items.GetCount());
    if (item_count < 2 || item_count > kProbeMaxBatchItems)
        return reject("生成链批次项数非法（至少 2 项）");
    if (!gen.IsReady())
        return reject("生成核未初始化");
    if (slot >= ClusterWorkItemGen::kStreamSlots)
        return reject("帧槽号超出 1u");
    if (work_item_capacity == 0 || work_item_capacity > ClusterWorkItemGen::kMaxCandidates)
        return reject("发射表容量非法");
    if (pool_.addr_meta == 0)
        return reject("生成链必须走真实共享池（先 SetPoolSource）");
    if (pool_.base_rows == nullptr || pool_.base_rows_count == 0
        || pool_.addr_geometry_base == 0)
        return reject("生成链缺少 ClusterGeometryBasePool 镜像/基址");
    if (!camera.IsValid())
        return reject("相机参数无效");

    // ── 候选行 = items 的 work item，但**必须清空三个绝对基址**（生成核负责填，自带即 rejected）──
    hgl::ValueArray<scene::ssbo::ClusterWorkItem> candidates;
    candidates.Resize(int(item_count));
    for (uint32_t i = 0; i < item_count; ++i)
    {
        scene::ssbo::ClusterWorkItem &c = candidates[int(i)];
        c = items[int(i)].work_item;
        c.cluster_first = 0u;
        c.group_first = 0u;
        c.descriptor_first = 0u;
    }

    ClusterWorkItemGenInput in{};
    in.candidates = candidates.GetData();
    in.candidate_count = item_count;
    in.capacity = work_item_capacity;
    in.addr_geometry_base = pool_.addr_geometry_base;
    in.geometry_base_capacity = pool_.base_rows_count;

    // 提交前用纯 CPU 参考生成核**预测**发射表：它给出容量口径，也让
    // 「GPU 发射集 == 预测发射集」本身成为一条判据（生产侧没有这个 oracle）。
    ClusterWorkItemGenResult pred{};
    if (!ClusterWorkItemGen::BuildReference(in, pool_.base_rows, pred))
        return reject("CPU 预测生成表失败");
    if (pred.rejected != 0)
        return reject("有候选被生成核判非法（基址未清空或 geometry_id 越界）");

    // 预测集与 items 的对应关系：容量给小时预测本身就会被截断 —— 这**不是**错误，而是
    // §4.2h 要演示的情形：宿主提交前无从得知，只能事后作废。这里只做统计，不拦。
    uint32_t predicted_missing = 0;
    for (uint32_t i = 0; i < item_count; ++i)
    {
        const scene::ssbo::ClusterWorkItem &wi = items[int(i)].work_item;
        bool found = false;
        const uint32_t scan = (pred.count < work_item_capacity) ? pred.count : work_item_capacity;
        for (uint32_t r = 0; r < scan && !found; ++r)
        {
            const scene::ssbo::ClusterWorkItem &e = pred.emitted[int(r)];
            found = (e.instance_row == wi.instance_row && e.part_row == wi.part_row);
        }
        if (!found)
            ++predicted_missing;
    }
    if (predicted_missing == item_count)
        return reject("预测发射集与宿主镜像完全无交集（池镜像与 items 不同源）");

    if (!gen.StreamPrepare(slot, in))
        return reject("生成链帧槽 Prepare 失败（候选数或容量超限）");

    ClusterCutProbeGenChain chain{};
    chain.gen = &gen;
    chain.slot = slot;
    chain.work_item_capacity = work_item_capacity;

    // 对拍段完全复用批次公共路径（cut 消费的是 GPU 发射表，不再是宿主上传的表）。
    // 容量不足时预测集 > capacity ⇒ 上面已 reject；这里若真机仍溢出，事后作废。
    const bool ok = RunBatchCommon(items, true, camera.pixel_threshold, &camera, batch, &chain);

    if (!batch.ran)
        return ok ? true : reject(batch.error ? batch.error : "生成链派发失败");

    ClusterWorkItemGenResult gres{};
    if (!gen.StreamReadback(slot, gres))
    {
        if (!ok)
            return false;
        return reject("生成链计数回读失败");
    }

    batch.gen_count = gres.count;
    batch.gen_overflow = gres.overflow;
    batch.gen_rejected = gres.rejected;
    batch.gen_capacity = gres.capacity;

    // §4.2h：溢出只能在 fence 之后观察到 ⇒ 整批作废（哪怕截断后的集合看着自洽）
    if (gres.overflow != 0 || gres.overflowed || gres.rejected != 0)
    {
        batch.equal = false;
        batch.error = "生成链容量不足/候选非法，整批作废";
        MLogErrorF(ECSCull,"[ClusterCutProbe] 生成链作废：count={} capacity={} overflow={} rejected={}",
                  gres.count, gres.capacity, gres.overflow, gres.rejected);
        return false;
    }
    if (gres.count != item_count)
    {
        batch.equal = false;
        return reject("GPU 发射行数与批内项数不一致");
    }

    // GPU 发射表逐字段等于宿主镜像（含生成核填入的绝对基址与 flags）
    for (uint32_t i = 0; i < item_count; ++i)
    {
        const scene::ssbo::ClusterWorkItem &wi = items[int(i)].work_item;
        bool matched = false;
        for (uint32_t r = 0; r < gres.count && !matched; ++r)
        {
            const scene::ssbo::ClusterWorkItem &e = gres.emitted[int(r)];
            if (e.instance_row != wi.instance_row || e.part_row != wi.part_row)
                continue;
            matched = (e.cluster_first == wi.cluster_first
                       && e.cluster_count == wi.cluster_count
                       && e.group_first == wi.group_first
                       && e.group_count == wi.group_count
                       && e.descriptor_first == wi.descriptor_first
                       && e.geometry_id == wi.geometry_id
                       && e.entity_index == wi.entity_index
                       && e.material_variant == wi.material_variant
                       && e.view_error_scale == wi.view_error_scale
                       && e.flags == wi.flags);
        }
        if (!matched)
        {
            batch.equal = false;
            return reject("GPU 发射行与宿主 work item 字段不一致");
        }
    }

    return ok;
}

bool ClusterCutProbe::RunCamera(const scene::ClusterGeometryData &clusters,
                                const scene::ssbo::ClusterWorkItem &work_item,
                                const scene::ClusterCameraParams &camera,
                                ClusterCutProbeResult &result,
                                const bool compare_exact_boundary)
{
    result = ClusterCutProbeResult{};
    result.camera_mode = true;

    auto reject = [&result](const char *why)
    {
        result.error = why;
        MLogErrorF(ECSCull,"[ClusterCutProbe] {}", why);
        return false;
    };

    if (!pipeline_ || !pipeline_nf_ || !pipeline_closure_ || !context_)
        return reject("探针未初始化");

    const uint32_t cluster_count = static_cast<uint32_t>(clusters.metas.GetCount());
    const uint32_t group_count = static_cast<uint32_t>(clusters.groups.GetCount());
    if (cluster_count == 0 || group_count == 0 || cluster_count > work_item.cluster_count)
        return reject("Cluster 数据与 WorkItem 不匹配");

    if (!camera.IsValid())
        return reject("相机参数无效");
    if (camera.l2w != nullptr && pool_.l2w == nullptr)
        return reject("给了逐实例矩阵但探针未设 L2W 表（GPU 读不到，两侧口径会分叉）");

    // ── 与 GPU 同口径：输入 float 化，px 走 WorkItem 的 16.16 定点字段 ──
    scene::ClusterCameraParams p = camera;
    p.l2w = nullptr;   // 同批次口径：矩阵只从探针上传的 L2W 表取，避免两侧分叉
    double l2w_row[16];
    p.eye[0] = double(float(camera.eye[0]));
    p.eye[1] = double(float(camera.eye[1]));
    p.eye[2] = double(float(camera.eye[2]));
    p.forward[0] = double(float(camera.forward[0]));
    p.forward[1] = double(float(camera.forward[1]));
    p.forward[2] = double(float(camera.forward[2]));
    p.scale = double(float(camera.scale));
    p.near_plane = double(float(camera.near_plane));

    bool px_overflowed = false;
    const uint32_t encoded_px = scene::EncodeViewErrorScale(p.PixelScale(), &px_overflowed);
    if (px_overflowed)
        return reject("px 超出 16.16 可表示范围");
    if (encoded_px == 0)
        return reject("px 定点量化后为 0（用例无判定意义）");

    // 让 CPU oracle 的 px 与 GPU 解出的 `float(enc)/65536` **逐位相同**：
    // 取 proj11 = ±1、viewport_height = 2q ⇒ PixelScale() = q（都是 2 的幂运算，double 精确）
    const double q = double(float(encoded_px)) / 65536.0;
    p.proj11 = (camera.proj11 >= 0.0) ? 1.0 : -1.0;
    p.viewport_height = 2.0 * q;

    // §4.2g：本 work item 的实例矩阵行（float→double 精确加宽，与 GPU 读到的同源同值）
    if (pool_.l2w != nullptr)
    {
        if (pool_.l2w_rows <= pool_.l2w_base_row)
            return reject("L2W 表行数不大于基行，没有可用行");
        const uint32_t l2w_capacity = pool_.l2w_rows - pool_.l2w_base_row;
        if (work_item.instance_row >= l2w_capacity)
            return reject("WorkItem 的 instance_row 越出 L2W 表");
        const float *m = pool_.l2w + (size_t(pool_.l2w_base_row) + work_item.instance_row) * 16u;
        for (int k = 0; k < 16; ++k)
            l2w_row[k] = double(m[k]);
        p.l2w = l2w_row;
    }
    if (!p.IsValid())
        return reject("归一化后的相机参数无效");

    // 正交口径以 WorkItem 位为准（§4.2f）：这里按 camera.ortho 覆写，两侧同源于此位
    scene::ssbo::ClusterWorkItem wi = work_item;
    wi.view_error_scale = encoded_px;
    if (p.ortho)
        wi.flags |= scene::ssbo::kClusterWorkItemFlagOrtho;
    else
        wi.flags &= ~scene::ssbo::kClusterWorkItemFlagOrtho;

    // 可比性门槛：float(GPU) 与 double(CPU) 只在判定离阈值足够远时才要求逐 ID 相等
    uint32_t margin_group = 0xFFFFFFFFu;
    const double margin = scene::ClusterCameraDecisionMargin(clusters, p, &margin_group);
    result.decision_margin = margin;
    result.margin_group = margin_group;
    if (margin < 0.0)
        return reject("误差球字段非法，无法评估可比性");
    if (!compare_exact_boundary && margin < ClusterCutProbeResult::kMinDecisionMargin)
        return reject("判定余量过小，CPU/GPU 结果不可比（换相机或阈值）");

    const uint32_t capacity = cluster_count;   // 最坏情况：整个 DAG 都被选中
    result.capacity = capacity;

    // ── CPU 参考相机 cut（NF + 闭包 + flat 选择 + 审计）先跑，失败即不派发 ──
    hgl::ValueArray<scene::ssbo::ClusterSelectedRow> ref_rows;
    ref_rows.Resize(int(capacity));
    scene::ClusterCutStats ref_stats;
    const scene::ClusterAbiResult ref = scene::BuildClusterCameraCut(
        clusters, p, wi, capacity, ref_rows.GetData(), ref_stats);
    if (!ref.ok)
        return reject(ref.error ? ref.error : "相机参考 cut 失败");

    result.cpu_selected = ref_stats.selected_clusters;
    result.cpu_triangles = ref_stats.selected_triangles;
    result.cpu_valid = ref_stats.valid;
    result.closure_flips = ref_stats.closure_flips;
    result.tri_leaf = ref_stats.tri_leaf;
    result.tri_lowest = ref_stats.tri_lowest;
    result.hole_leaves = ref_stats.hole_leaves;
    result.duplicate_leaves = ref_stats.duplicate_leaves;
    result.substitute_mismatches = ref_stats.substitute_mismatches;

    return RunGpu(clusters, wi, capacity, ref_rows, true, p.pixel_threshold, &p, result);
}

}//namespace hgl::ecs
