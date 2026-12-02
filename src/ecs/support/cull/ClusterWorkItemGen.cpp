#include <hgl/ecs/support/cull/ClusterWorkItemGen.h>

#include <hgl/graph/core/GraphicsContext.h>
#include <hgl/graph/module/ShaderProgramManager.h>
#include <hgl/log/Log.h>
#include <hgl/mtl/ShaderLibrarySource.h>
#include <hgl/vk/VKDevice.h>
#include <hgl/vk/VKQueue.h>
#include <hgl/vk/buffer/DeviceBuffer.h>
#include <hgl/vk/buffer/IGPUBuffer.h>
#include <hgl/vk/pipeline/VKComputePipeline.h>

#include <cstring>

namespace hgl::ecs
{
namespace
{
    /// 与 cluster_work_item_gen.comp 的 push_constant 逐字段一致（4×u64 + 4×u32 = 48B）
    constexpr uint32_t kGenPushBytes = 48;
    constexpr uint32_t kGenLocalSize = 64;      // local_size_x
    constexpr uint32_t kGenCountWords = 4;      // [count, overflow, capacity, rejected]

    struct ClusterWorkItemGenPush
    {
        uint64_t addr_candidate;
        uint64_t addr_emitted;
        uint64_t addr_geom_base;
        uint64_t addr_count;

        uint32_t candidate_count;
        uint32_t geom_base_capacity;
        uint32_t mode_flags;                    // 保留，必须为 0
        uint32_t reserved;
    };
    static_assert(sizeof(ClusterWorkItemGenPush) == kGenPushBytes,
                  "push constant 必须与 cluster_work_item_gen.comp 逐字节一致");
}//namespace

ClusterWorkItemGen::~ClusterWorkItemGen()
{
    Shutdown();
}

bool ClusterWorkItemGen::Init(graph::GraphicsContext *context)
{
    if (pipeline_)
        return true;
    if (!context)
    {
        GLogError(u8"[ClusterWorkItemGen] Init: context 为空");
        return false;
    }
    context_ = context;

    auto *shader_manager = context->GetMaterialManager();
    if (!shader_manager)
    {
        GLogError(u8"[ClusterWorkItemGen] Init: ShaderProgramManager 不可用");
        context_ = nullptr;
        return false;
    }

    AnsiString source;
    const OSString rel = OS_TEXT("module/cluster/cluster_work_item_gen.comp");
    if (!graph::mtl::ReadShaderLibraryText(rel, source) || source.IsEmpty())
    {
        GLogError(u8"[ClusterWorkItemGen] Init: 读不到着色器 %ls", rel.c_str());
        context_ = nullptr;
        return false;
    }

    pipeline_ = shader_manager->CreateComputePipeline("ClusterWorkItemGen.Pipeline",
                                                      source, kGenPushBytes);
    if (!pipeline_)
    {
        GLogError(u8"[ClusterWorkItemGen] Init: compute 管线创建失败（%ls，见上面的编译诊断）",
                  rel.c_str());
        context_ = nullptr;
        return false;
    }

    GLogInfo(u8"[ClusterWorkItemGen] compute 管线就绪（push %uB）", kGenPushBytes);
    return true;
}

void ClusterWorkItemGen::Shutdown()
{
    // 管线归 ShaderProgramManager 所有，这里只断引用
    pipeline_ = nullptr;
    context_ = nullptr;
}

bool ClusterWorkItemGen::BuildReference(const ClusterWorkItemGenInput &in,
                                        const graph::ssbo::ClusterGeometryBaseRow *base_rows,
                                        ClusterWorkItemGenResult &result)
{
    auto reject = [&result](const char *why)
    {
        result.error = why;
        return false;
    };

    if (!in.candidates || in.candidate_count == 0 || in.capacity == 0)
        return reject("生成输入非法");
    if (in.candidate_count > kMaxCandidates)
        return reject("候选行数超过单批上限");
    if (in.geometry_base_capacity == 0)
        return reject("基址表容量为 0");
    if (!base_rows)
        return reject("缺少基址表宿主镜像");

    result.candidate_count = in.candidate_count;
    result.capacity = in.capacity;
    result.emitted.Resize(int(in.capacity));

    using namespace graph::ssbo;
    uint32_t valid = 0, rejected = 0;
    for (uint32_t i = 0; i < in.candidate_count; ++i)
    {
        const ClusterWorkItem &c = in.candidates[int(i)];

        // 与核内同序的三条非法判定
        if (c.cluster_first != 0u || c.group_first != 0u || c.descriptor_first != 0u)
        {
            ++rejected;
            continue;
        }
        if (c.geometry_id == 0u || c.geometry_id >= in.geometry_base_capacity)
        {
            ++rejected;
            continue;
        }
        const ClusterGeometryBaseRow &b = base_rows[int(c.geometry_id)];
        if ((b.flags & kClusterGeometryBaseFlagHasDag) == 0u)
            continue;                                   // 无 DAG ⇒ 正常跳过
        if (b.cluster_count == 0u || b.group_count == 0u)
        {
            ++rejected;
            continue;
        }

        // 与核内同口径：先占位再判容量（溢出也计入 count，只是不写行）
        const uint32_t slot = valid++;
        if (slot >= in.capacity)
            continue;

        ClusterWorkItem &w = result.emitted[int(slot)];
        w = c;
        w.cluster_first = b.cluster_first;
        w.cluster_count = b.cluster_count;
        w.group_first = b.group_first;
        w.group_count = b.group_count;
        w.descriptor_first = b.descriptor_first;
        w.flags = kClusterWorkItemFlagHasLod | (c.flags & kClusterWorkItemFlagOrtho);
    }

    result.count = valid;
    result.rejected = rejected;
    result.overflow = (valid > in.capacity) ? (valid - in.capacity) : 0u;
    result.overflowed = (valid > in.capacity);
    result.ran = true;
    return true;
}

bool ClusterWorkItemGen::Run(const ClusterWorkItemGenInput &in, ClusterWorkItemGenResult &result)
{
    result = ClusterWorkItemGenResult{};

    auto reject = [&result](const char *why)
    {
        result.error = why;
        GLogError(u8"[ClusterWorkItemGen] %s", why);
        return false;
    };

    if (!pipeline_ || !context_)
        return reject("生成核未初始化");
    if (!in.candidates || in.candidate_count == 0 || in.candidate_count > kMaxCandidates)
        return reject("候选表为空或超过单批上限");
    if (in.capacity == 0)
        return reject("发射表容量为 0");
    if (in.addr_geometry_base == 0 || in.geometry_base_capacity == 0)
        return reject("基址表地址/容量未设置");

    auto *device = context_->GetDevice();
    if (!device)
        return reject("VkDevice 不可用");

    constexpr VkBufferUsageFlags kUsage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    // 计数初值 [0, 0, capacity, 0]：count/overflow/rejected 靠 atomicAdd 累加，初值必须为 0
    uint32_t count_init[kGenCountWords] = { 0u, 0u, in.capacity, 0u };

    graph::DeviceBuffer *buf_candidate = nullptr;
    graph::DeviceBuffer *buf_emitted = nullptr;
    graph::DeviceBuffer *buf_count = nullptr;

    auto cleanup = [&]()
    {
        delete buf_candidate;
        delete buf_emitted;
        delete buf_count;
    };

    buf_candidate = device->CreateBuffer(kUsage,
                                         sizeof(graph::ssbo::ClusterWorkItem) * in.candidate_count,
                                         in.candidates, graph::BufferAllocPolicy::CPUVisible);
    // 0xDEADBEEF 填充：任何「写了半行」或「读到未发射行」都能一眼看出
    {
        hgl::ValueArray<uint32_t> sentinel;
        const int words = int(in.capacity) * int(sizeof(graph::ssbo::ClusterWorkItem) / sizeof(uint32_t));
        sentinel.Resize(words);
        uint32_t *sv = sentinel.GetData();
        for (int i = 0; i < words; ++i)
            sv[i] = 0xDEADBEEFu;
        buf_emitted = device->CreateBuffer(kUsage,
                                           sizeof(graph::ssbo::ClusterWorkItem) * in.capacity,
                                           sentinel.GetData(), graph::BufferAllocPolicy::CPUVisible);
    }
    buf_count = device->CreateBuffer(kUsage, sizeof(count_init), count_init,
                                     graph::BufferAllocPolicy::CPUVisible);

    if (!buf_candidate || !buf_emitted || !buf_count)
    {
        cleanup();
        return reject("生成核缓冲创建失败");
    }

    ClusterWorkItemGenPush pc{};
    pc.addr_candidate = device->GetBufferDeviceAddressAligned16(buf_candidate->GetBuffer());
    pc.addr_emitted = device->GetBufferDeviceAddressAligned16(buf_emitted->GetBuffer());
    pc.addr_geom_base = in.addr_geometry_base;
    pc.addr_count = device->GetBufferDeviceAddressAligned16(buf_count->GetBuffer());
    pc.candidate_count = in.candidate_count;
    pc.geom_base_capacity = in.geometry_base_capacity;
    pc.mode_flags = 0u;
    pc.reserved = 0u;

    graph::DeviceQueue *queue = device->CreateQueue("ClusterWorkItemGen.Queue", 1);
    if (!queue)
    {
        cleanup();
        return reject("队列创建失败");
    }

    bool submitted = false;
    {
        const VkCommandBuffer cb = device->CreateCommandBuffer("ClusterWorkItemGen.Cmd");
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
                           0, kGenPushBytes, &pc);
        vkCmdDispatch(cb, (in.candidate_count + kGenLocalSize - 1) / kGenLocalSize, 1, 1);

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

    // ── 回读计数 ──
    uint32_t count_read[kGenCountWords] = { 0u, 0u, 0u, 0u };
    {
        const auto *mapped = static_cast<const uint32_t *>(
            buf_count->GetGPUBuffer()->Map(0, sizeof(count_read)));
        if (!mapped)
        {
            cleanup();
            return reject("count 映射失败");
        }
        std::memcpy(count_read, mapped, sizeof(count_read));
        buf_count->GetGPUBuffer()->Unmap();
    }
    result.count = count_read[0];
    result.overflow = count_read[1];
    result.capacity = count_read[2];
    result.rejected = count_read[3];
    result.candidate_count = in.candidate_count;
    result.overflowed = (result.count > in.capacity);
    if (result.capacity != in.capacity)
    {
        cleanup();
        return reject("count 缓冲 capacity 槽被改写");
    }

    // ── 回读发射行（整段回读：未写入的行仍是 0xDEADBEEF 哨兵，可据此自证「没多写」）──
    result.emitted.Resize(int(in.capacity));
    if (in.capacity != 0)
    {
        const auto *mapped = static_cast<const graph::ssbo::ClusterWorkItem *>(
            buf_emitted->GetGPUBuffer()->Map(0, sizeof(graph::ssbo::ClusterWorkItem) * in.capacity));
        if (!mapped)
        {
            cleanup();
            return reject("emitted 映射失败");
        }
        std::memcpy(result.emitted.GetData(), mapped,
                    sizeof(graph::ssbo::ClusterWorkItem) * in.capacity);
        buf_emitted->GetGPUBuffer()->Unmap();
    }

    cleanup();
    result.ran = true;
    return true;
}
}//namespace hgl::ecs
