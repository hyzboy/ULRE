/**
 * rh11-gpu-geometry：几何资产「凭据 scoped 退休」的真机验收。
 *
 * 验收对象是生产链本身，不是台架替身：
 *   GeometryAssetRegistry::RetireGeometryAssetByCredential → BeginRetire（S3 单资产豁免）
 *   → GeometryRetireProbeGate（凭据通道）→ 10 段归还 + 基址行清零 + 行号归还
 *   → GlobalSSBOBufferRegistry::CollectRetiredRowPools（有限水位行回收）。
 *
 * 观测手段全部是真机字节：把 MeshDrawParams 行与 ClusterGeometryBasePool 基址行从
 * SSBO arena 拷进读回缓冲，Map / InvalidateMapped 之后逐字比对。
 *
 * 诚实边界（不掩盖）：
 *  1. 基址行清零目标是 ClusterGeometryBasePool，不是 MeshDrawParams。后者按有限
 *     ready_epoch 归还，在 CollectRetiredRowPools 之前行仍 Active、字节不变。
 *  2. BeginRetire 受理末尾会自泵一次（无 oracle），所以 rounds / released 基线必须在
 *     受理之后取，否则「泵恰好释放 1」会被那一次自泵污染。
 *  3. 运行期单资产卸载门禁恒关（OpenGeometryUnloadGate 无生产调用者），凭据是
 *     per-request 豁免。本测试刻意不开闸，断言的就是「闸门关着也能凭据退役」。
 *  4. GraphicsContext::Initialize 从不 SetRetireClockQueue，故
 *     IsBoundedRetireEvidenceActive 恒 false，泵喂给水位通道的 proven epoch 恒 0。
 *     本测试走凭据通道，与水位通道互斥。
 *  5. Geometry 对象由 CreateGeometryFromSpec 内部 new，测试无法子类计数；它的
 *     「恰好销毁一次」由 GetRetirePumpReleased 恰好加一、GetRetiringCount 归零、
 *     重复泵零释放三项间接证明。GeometryAsset 侧是直接计数（虚析构）。
 */

#include <hgl/render/vulkan/Instance.h>
#include "LifecycleTestAccess.h"
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/ActiveRowPool.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/core/CredentialRetireBook.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAssetSpec.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/assets/GeometryRetirement.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/mtl/ShaderBufferSources.h>
#include <hgl/scene/ssbo/SSBOTypes.h>
#include <hgl/scene/ssbo/ClusterRows.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/platform/Window.h>
#include <hgl/type/Smart.h>
#include <hgl/time/Time.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"

#include <cstdint>
#include <cstddef>
#include <cstring>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    constexpr uint32       kDrawRowBytes  = uint32(sizeof(::hgl::mtl::MeshDrawParams));
    constexpr uint32       kBaseRowBytes  = uint32(sizeof(ssbo::ClusterGeometryBaseRow));
    constexpr uint32       kBaseDstOffset = 128;      // 16 对齐，且大于绘制参数行宽
    constexpr uint32       kReadbackBytes = 256;
    constexpr VkDeviceSize kFillBytes     = VkDeviceSize(128) * 1024 * 1024;
    constexpr uint32       kFillRounds    = 8;
    constexpr int          kPumpBudget    = 1024;

    struct Probe
    {
        Window                                *win        = nullptr;
        Instance                        *inst       = nullptr;
        Device                          *device     = nullptr;
        hgl::render::vulkan::Queue                           *obs_queue  = nullptr;
        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t                               validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();
            win = CreateRenderWindow(OS_TEXT("TestGeometryRetireGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();
            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestGeometryRetireGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            obs_queue = device->CreateQueue(ObjectNameBuilder("GeoRetireObsQueue"), 4);
            return obs_queue != nullptr;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();
            if (device && device->AreAdmissionsOpen())
                device->WaitIdle();
            if (obs_queue)
            {
                delete obs_queue;
                obs_queue = nullptr;
            }
            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功");
                Check(device->GetTrackedObjectCount() == 0, "设备关闭后不得残留被跟踪对象");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }
            if (validation)
                validation_errors = validation->TotalErrors();
            if (inst)
            {
                delete inst;
                inst = nullptr;
            }
            if (win)
            {
                delete win;
                win = nullptr;
            }
        }
    };

    bool WaitProven(hgl::render::vulkan::Queue &queue, const GpuSubmissionToken &token)
    {
        if (!token.IsValid())
            return false;
        for (int i = 0; i < 500; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.01);
        }
        return false;
    }

    // 只录制、不提交：把两个观测池的脏行 flush 到设备侧，再拷进读回缓冲。
    bool RecordRows(GlobalSSBOBufferRegistry &ssbo, const uint32 row,
                    Buffer &dst, const VkCommandBuffer cb)
    {
        const ::hgl::scene::GlobalSSBOType types[2] = { ::hgl::scene::GlobalSSBOType::MeshDrawParams,
                                          ::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool };
        for (int i = 0; i < 2; ++i)
        {
            ActiveRowPool *pool = ssbo.GetPool(types[i]);
            if (!Check(pool != nullptr, "观测池必须存在"))
                return false;
            GPUBuffer *gpu = pool->GetGPUBuffer();
            if (!Check(gpu != nullptr, "观测池必须有 GPU 缓冲"))
                return false;
            if (gpu->IsDirty())
                gpu->CopyToDevice(cb);
        }

        VkMemoryBarrier barrier{};
        barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &barrier, 0, nullptr, 0, nullptr);

        VkBufferCopy region{};
        region.srcOffset = VkDeviceSize(row) * kDrawRowBytes;
        region.dstOffset = 0;
        region.size      = kDrawRowBytes;
        vkCmdCopyBuffer(cb, ssbo.GetPool(types[0])->GetGPUBuffer()->GetVkDeviceBuffer(),
                        dst.GetBuffer(), 1, &region);

        region.srcOffset = VkDeviceSize(row) * kBaseRowBytes;
        region.dstOffset = kBaseDstOffset;
        region.size      = kBaseRowBytes;
        vkCmdCopyBuffer(cb, ssbo.GetPool(types[1])->GetGPUBuffer()->GetVkDeviceBuffer(),
                        dst.GetBuffer(), 1, &region);
        return true;
    }

    bool ReadBack(Buffer &dst, unsigned char *out)
    {
        DeviceMemory *mem = dst.GetMemory();
        if (!Check(mem != nullptr, "读回缓冲必须有宿主可见内存"))
            return false;
        void *mapped = mem->Map(0, kReadbackBytes);
        if (!Check(mapped != nullptr, "读回缓冲必须可映射"))
            return false;
        mem->InvalidateMapped();
        memcpy(out, mapped, kReadbackBytes);
        mem->Unmap();
        return true;
    }

    bool SampleNow(Probe &p, GlobalSSBOBufferRegistry &ssbo, const uint32 row,
                   Buffer &dst, unsigned char *out)
    {
        RenderCmdBuffer *cmd = p.device->CreateRenderCommandBuffer(ObjectNameBuilder("GeoRetireSampleCmd"));
        if (!Check(cmd != nullptr, "采样命令缓冲必须创建成功"))
            return false;

        bool ok = false;
        const VkCommandBuffer cb = VkCommandBuffer(*cmd);
        if (Check(cmd->Begin(), "采样命令缓冲必须可开始录制"))
        {
            if (RecordRows(ssbo, row, dst, cb) && Check(cmd->End(), "采样命令缓冲必须可结束录制"))
            {
                const SubmitResult res = p.obs_queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
                if (Check(res.IsSubmitted(), "采样提交必须成功"))
                    ok = Check(WaitProven(*p.obs_queue, res.token), "采样提交必须拿到完成证明");
            }
        }
        delete cmd;
        if (!ok)
            return false;
        return ReadBack(dst, out);
    }

    bool AllZero(const unsigned char *bytes, const uint32 count)
    {
        for (uint32 i = 0; i < count; ++i)
            if (bytes[i] != 0)
                return false;
        return true;
    }

    uint64_t ReadU64(const unsigned char *bytes, const size_t offset)
    {
        uint64_t value = 0;
        memcpy(&value, bytes + offset, sizeof(value));
        return value;
    }

    uint32_t ReadU32(const unsigned char *bytes, const size_t offset)
    {
        uint32_t value = 0;
        memcpy(&value, bytes + offset, sizeof(value));
        return value;
    }

    class CountedAsset : public GeometryAsset
    {
    public:
        static int live;

        CountedAsset(GeometryAssetRegistry *reg, Device *dev, BufferManager *bm)
            : GeometryAsset(reg, dev, bm)
        {
            ++live;
        }

        ~CountedAsset() override
        {
            --live;
        }
    };

    int CountedAsset::live = 0;

    GeometryAssetSpec MakeCubeSpec(const char *name)
    {
        GeometryAssetSpec spec;
        spec.schema = 1;
        spec.name   = name;
        spec.kind   = GeometryAssetKind::Builtin;
        spec.shape  = BuiltinShapeKind::Cube;
        return spec;
    }
} // namespace

namespace
{
    // 资产 A：在飞凭据退役的完整链路。
    bool RunInflightRound(Probe &p, GraphicsContext &gc)
    {
        GeometryAssetRegistry    *registry = gc.GetGeometryAssetRegistry();
        GlobalSSBOBufferRegistry *ssbo     = gc.GetGlobalSSBOBufferRegistry();
        if (!Check(registry != nullptr && ssbo != nullptr, "几何注册表与 SSBO 注册表必须就绪"))
            return false;

        Check(registry->IsGeometryUnloadGateClosed(), "运行期单资产卸载门禁必须处于关闭态");
        Check(!registry->IsBoundedRetireEvidenceActive(), "无退役时钟队列时水位通道必须未激活");
        Check(ssbo->AreAdmissionsOpen(), "SSBO 准入必须开启");
        Check(ssbo->IsGPURetireOpen(), "SSBO 退役闸门必须开启");

        ActiveRowPool *draw_pool = ssbo->GetPool(::hgl::scene::GlobalSSBOType::MeshDrawParams);
        ActiveRowPool *base_pool = ssbo->GetPool(::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool);
        if (!Check(draw_pool != nullptr && base_pool != nullptr, "两张观测池必须存在"))
            return false;
        Check(draw_pool->GetRowBytes() == kDrawRowBytes, "绘制参数行宽必须与 CPU 结构一致");
        Check(base_pool->GetRowBytes() == kBaseRowBytes, "Cluster 基址行宽必须与 CPU 结构一致");

        CountedAsset *asset = new CountedAsset(registry, p.device, gc.GetBufferManager());
        if (!Check(asset->SetupFromSpec(MakeCubeSpec("gpu-geo-retire-a")), "内置立方体必须装配成功"))
            return false;
        if (!Check(asset->IsReady(), "内置几何必须立即可画"))
            return false;

        Geometry *geo = asset->GetGeometry();
        if (!Check(geo != nullptr, "几何体必须存在"))
            return false;
        const uint32 row = geo->GetGeometryID();
        if (!Check(row != 0, "真实上下文下几何必须自动登记到 MeshDrawParams 池"))
            return false;
        Check(GeometryState::Active == geo->GetGeometryState(), "新建几何必须处于 Active");
        Check(ssbo->IsActive(::hgl::scene::GlobalSSBOType::MeshDrawParams, row), "登记后的行必须 Active");

        if (!Check(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(*registry,asset), "资产必须登记进几何注册表"))
            return false;
        const GeometryHandle handle = registry->HandleOf(asset);
        if (!Check(handle.IsValid() && registry->IsGeometryHandleAlive(handle), "登记后句柄必须可解析"))
            return false;

        const int resident0 = registry->GetResidentCount();

        Buffer *readback = p.device->CreateBuffer(ObjectNameBuilder("GeoRetireReadback"),
                                                        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                        kReadbackBytes, kReadbackBytes, nullptr,
                                                        BufferAllocPolicy::Readback);
        if (!Check(readback != nullptr, "读回缓冲必须创建成功"))
            return false;

        unsigned char baseline[kReadbackBytes] = {};
        if (!SampleNow(p, *ssbo, row, *readback, baseline))
            return false;

        const uint64_t addr_position = ReadU64(baseline, offsetof(::hgl::mtl::MeshDrawParams, addr_position));
        Check(addr_position != 0, "基线绘制参数行必须带有真实顶点基址");
        const uint32 cluster_count = ReadU32(baseline, kBaseDstOffset + offsetof(ssbo::ClusterGeometryBaseRow, cluster_count));
        const uint32 base_flags    = ReadU32(baseline, kBaseDstOffset + offsetof(ssbo::ClusterGeometryBaseRow, flags));
        Check((base_flags & ssbo::kClusterGeometryBaseFlagHasDag) != 0u == (cluster_count != 0u),
              "基址行 HasDag 标志必须与 cluster_count 一致");

        // 在飞窗口：同一命令缓冲里先拷观测行，再重复填充 128 MiB 设备缓冲。
        // 填充需要毫秒级，提交返回与预言机查询之间只有微秒级间隔，Pending 是可稳定观测的事实。
        Buffer *fill = p.device->CreateBuffer(ObjectNameBuilder("GeoRetireFill"),
                                                    VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                    kFillBytes, kFillBytes, nullptr,
                                                    BufferAllocPolicy::GPUDeviceLocal);
        if (!Check(fill != nullptr, "在飞窗口的大块填充缓冲必须创建成功"))
            return false;

        RenderCmdBuffer *cmd = p.device->CreateRenderCommandBuffer(ObjectNameBuilder("GeoRetireInflightCmd"));
        if (!Check(cmd != nullptr, "在飞命令缓冲必须创建成功"))
            return false;

        const VkCommandBuffer cb = VkCommandBuffer(*cmd);
        if (!Check(cmd->Begin(), "在飞命令缓冲必须可开始录制"))
            return false;
        if (!RecordRows(*ssbo, row, *readback, cb))
            return false;
        for (uint32 i = 0; i < kFillRounds; ++i)
            vkCmdFillBuffer(cb, fill->GetBuffer(), 0, kFillBytes, 0xA5A5A5A5u);
        if (!Check(cmd->End(), "在飞命令缓冲必须可结束录制"))
            return false;

        const SubmitResult res = p.obs_queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
        if (!Check(res.IsSubmitted(), "在飞提交必须成功"))
            return false;
        const GpuSubmissionToken token = res.token;
        if (!Check(token.IsValid(), "在飞提交必须产出有效凭据"))
            return false;

        DeviceQueueCompletionOracle oracle(p.obs_queue);
        if (!Check(oracle.Query(token) == SubmissionCompletion::Pending,
                   "大块填充仍在飞时凭据必须判 Pending"))
            return false;

        const uint32 pinned_before = ssbo->GetPinnedRowCount();
        if (!Check(registry->RetireGeometryAssetByCredential(handle, token, "gpu-geo-inflight"),
                   "闸门关闭下凭据退役必须被受理"))
            return false;
        Check(registry->GetRetiringCount() == 1, "受理后必须恰好一条退休记录");
        Check(!registry->IsGeometryHandleAlive(handle), "受理即逻辑失效");
        Check(registry->GetResidentCount() == resident0 - 1, "受理后常驻计数必须减一");
        Check(CountedAsset::live == 1, "受理不等于销毁：资产对象必须仍存活");
        Check(ssbo->IsActive(::hgl::scene::GlobalSSBOType::MeshDrawParams, row), "受理不等于归还：行必须仍 Active");

        // BeginRetire 末尾自泵一次，基线必须在受理之后取。
        const int rounds0   = registry->GetRetirePumpRounds();
        const int released0 = registry->GetRetirePumpReleased();
        Check(registry->PumpGeometryRetirement(kPumpBudget, &oracle) == 0,
              "凭据未证明时泵必须一个字节都不归还");
        Check(registry->GetRetirePumpRounds() == rounds0 + 1, "空转也必须计一轮");
        Check(registry->GetRetirePumpReleased() == released0, "未证明不得释放");
        Check(registry->GetRetiringCount() == 1, "未证明的记录必须留在退休表");
        Check(ssbo->GetPinnedRowCount() == pinned_before, "未证明不得产生待回收行");

        if (!Check(WaitProven(*p.obs_queue, token), "在飞提交必须最终完成"))
            return false;
        delete cmd;
        cmd = nullptr;

        unsigned char proven[kReadbackBytes] = {};
        if (!SampleNow(p, *ssbo, row, *readback, proven))
            return false;
        Check(memcmp(proven, baseline, kDrawRowBytes) == 0,
              "完成证明后、泵之前，绘制参数行必须与基线逐字相同");

        Check(registry->PumpGeometryRetirement(kPumpBudget, &oracle) == 1,
              "凭据证明后泵必须恰好释放一条记录");
        Check(registry->GetRetirePumpReleased() == released0 + 1, "释放计数必须恰好加一");
        Check(registry->GetRetiringCount() == 0, "退休表必须清空");
        Check(CountedAsset::live == 0, "资产对象必须恰好销毁一次");
        Check(ssbo->IsActive(::hgl::scene::GlobalSSBOType::MeshDrawParams, row),
              "有限水位归还在回收之前行仍 Active");
        Check(ssbo->GetPinnedRowCount() > pinned_before, "有限水位归还必须留下待回收行");

        unsigned char retired[kReadbackBytes] = {};
        if (!SampleNow(p, *ssbo, row, *readback, retired))
            return false;
        Check(memcmp(retired, baseline, kDrawRowBytes) == 0,
              "绘制参数行在回收之前不得被改写");
        Check(AllZero(retired + kBaseDstOffset, kBaseRowBytes),
              "退役后 Cluster 基址行必须全零");

        Check(registry->PumpGeometryRetirement(kPumpBudget, &oracle) == 0, "重复泵必须零释放");
        Check(registry->GetRetirePumpReleased() == released0 + 1, "重复泵不得再计数");

        const uint64_t epoch = GeometryRetireEpochFromSubmit(token.submit_serial);
        Check(epoch != UINT64_MAX, "凭据派生的水位必须有限");
        const uint32 active_before = ssbo->GetActiveCount(::hgl::scene::GlobalSSBOType::MeshDrawParams);
        Check(ssbo->CollectRetiredRowPools(epoch) >= 1u, "到达水位后必须回收到行");
        Check(!ssbo->IsActive(::hgl::scene::GlobalSSBOType::MeshDrawParams, row), "回收后行必须不再 Active");
        Check(ssbo->GetActiveCount(::hgl::scene::GlobalSSBOType::MeshDrawParams) == active_before - 1u,
              "活跃行计数必须恰好减一");

        unsigned char recycled[kReadbackBytes] = {};
        if (!SampleNow(p, *ssbo, row, *readback, recycled))
            return false;
        Check(AllZero(recycled, kDrawRowBytes), "回收复用之前绘制参数行必须被清零");

        BufferLifecycleAccess::Destroy(readback);
        BufferLifecycleAccess::Destroy(fill);
        return true;
    }

    // 资产 B：无凭据拒绝 + park + 帧边界派发的负路径与补救路径。
    bool RunDispatchRound(Probe &p, GraphicsContext &gc)
    {
        GeometryAssetRegistry *registry = gc.GetGeometryAssetRegistry();
        CredentialRetireBook  *book     = gc.GetCredentialRetireBook();
        if (!Check(registry != nullptr && book != nullptr, "几何注册表与凭据簿必须就绪"))
            return false;

        CountedAsset *asset = new CountedAsset(registry, p.device, gc.GetBufferManager());
        if (!Check(asset->SetupFromSpec(MakeCubeSpec("gpu-geo-retire-b")), "第二个内置立方体必须装配成功"))
            return false;
        if (!Check(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(*registry,asset), "第二个资产必须登记进几何注册表"))
            return false;
        const GeometryHandle handle = registry->HandleOf(asset);
        if (!Check(handle.IsValid(), "第二个资产句柄必须有效"))
            return false;

        const int refused0 = registry->GetRefusedSingleUnloadCount();
        Check(!registry->BeginRetire(asset, "gpu-geo-no-credential"),
              "闸门关闭且无凭据时单资产退役必须被拒");
        Check(registry->GetRefusedSingleUnloadCount() == refused0 + 1, "拒绝必须计数");
        Check(registry->IsGeometryHandleAlive(handle), "被拒后句柄必须仍存活");
        Check(book->GeometryRequests().GetCount() == 1, "被拒句柄必须 park 进凭据簿");
        Check(CountedAsset::live == 1, "被拒不得销毁资产");

        Check(!registry->RetireGeometryAssetByCredential(handle, GpuSubmissionToken(), "gpu-geo-invalid-token"),
              "无效凭据必须前置拒绝");
        Check(!registry->RetireGeometryAssetByCredential(GeometryHandle(), GpuSubmissionToken(), "gpu-geo-invalid-handle"),
              "无效句柄必须前置拒绝");
        Check(book->GeometryRequests().GetCount() == 1, "前置拒绝不得改变凭据簿");
        Check(registry->GetRefusedSingleUnloadCount() == refused0 + 1, "前置拒绝不得计入单资产拒绝");
        Check(registry->GetRetiringCount() == 0, "前置拒绝不得建立退休记录");

        RenderCmdBuffer *cmd = p.device->CreateRenderCommandBuffer(ObjectNameBuilder("GeoRetireDispatchCmd"));
        if (!Check(cmd != nullptr, "派发命令缓冲必须创建成功"))
            return false;
        if (!Check(cmd->Begin(), "派发命令缓冲必须可开始录制"))
            return false;
        if (!Check(cmd->End(), "派发命令缓冲必须可结束录制"))
            return false;
        const SubmitResult res = p.obs_queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
        if (!Check(res.IsSubmitted(), "派发提交必须成功"))
            return false;
        const GpuSubmissionToken token = res.token;
        const bool proven = Check(WaitProven(*p.obs_queue, token), "派发提交必须拿到完成证明");
        delete cmd;
        if (!proven)
            return false;

        Check(gc.DispatchCredentialRetires(token) >= 1u, "帧边界派发必须消费 park 的几何句柄");
        Check(book->GeometryRequests().GetCount() == 0, "派发后凭据簿必须清空");
        Check(!registry->IsGeometryHandleAlive(handle), "派发受理后句柄必须失效");
        Check(registry->GetRetiringCount() == 1, "派发受理后必须恰好一条退休记录");

        const int released0 = registry->GetRetirePumpReleased();
        DeviceQueueCompletionOracle oracle(p.obs_queue);
        Check(registry->PumpGeometryRetirement(kPumpBudget, &oracle) == 1,
              "派发凭据已证明，泵必须恰好释放一条记录");
        Check(registry->GetRetirePumpReleased() == released0 + 1, "派发路径释放计数必须恰好加一");
        Check(registry->GetRetiringCount() == 0, "派发路径退休表必须清空");
        Check(CountedAsset::live == 0, "第二个资产也必须恰好销毁一次");
        return true;
    }

    void RunGeometryRetireGPU(Probe &p)
    {
        // GraphicsContext 析构按 fail-fast 契约 abort；关闭未到终态宁可丢弃所有权，
        // 也不把一次失败升级成整个套件崩溃。
        hgl::AutoDelete<GraphicsContext> graphics{ new GraphicsContext(p.device) };
        auto close_terminal = [&graphics]() -> bool {
            for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
                graphics->Close();
            if (graphics->IsClosed())
                return true;
            const DeviceCloseReport &report = graphics->GetCloseReport();
            GLogError(u8"上下文关闭未到终态：status=%d stage=%d，丢弃所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        const uint32_t contributors_before_initialize = p.device->GetCloseContributorCount();

        if (!Check(graphics->Initialize(), "GraphicsContext 初始化必须完成（失败即缺陷，不算环境跳过）"))
        {
            close_terminal();
            return;
        }

        Check(contributors_before_initialize == 0u &&
                  p.device->GetCloseContributorCount() == 1u,
              "回归台架必须仅有 GraphicsContext 这一个关闭贡献者");
        Check(p.device->AreAdmissionsOpen() && !p.device->IsQuiesceProven(),
              "独立关闭回归必须处于设备开放提交且未静默状态");

        // B-3 基线：必须在任何资产建/退休动作之前取，才能证明「全程零拒绝」。
        uint32_t refused_row_retirements_baseline = 0;
        uint32_t refused_row_admissions_baseline  = 0;

        if (GlobalSSBOBufferRegistry *ssbo = graphics->GetGlobalSSBOBufferRegistry())
        {
            refused_row_retirements_baseline = ssbo->GetRefusedRetirementCount();
            refused_row_admissions_baseline  = ssbo->GetRefusedAdmissionCount();
        }
        else
        {
            Check(false, "B-3 行池注册表必须随上下文初始化就绪");
        }

        RunInflightRound(p, *graphics);
        RunDispatchRound(p, *graphics);

        // ── B-3：行池收敛审计（rh7-active-row-pool）────────────────────────
        //
        // `ActiveRowPool` 在「GPU 退休未开闸」期间只把释放转成 pin 并
        // `NoteRetireRefusal`（只记账、不存指针）—— 也就是说，一旦上游 owner 没在
        // 关闭前归还行段，这里既不会崩也不会报错，只会留下永久的拒绝计数。
        //
        // 因此本节点把「上游全部闭环」变成可回归的证据：完整走完两轮几何退休 +
        // 凭据派发之后，行池的**拒绝计数不得增长**（有任何一条被拒，说明某个
        // owner 把归还责任丢给了池子）。行级的实际回收由 RunInflightRound 的
        // `CollectRetiredRowPools` + `GetActiveCount` 断言覆盖，这里只钉
        // 「没有谁被迫拒绝释放」这一条上游不变量。
        {
            GlobalSSBOBufferRegistry *ssbo = graphics->GetGlobalSSBOBufferRegistry();

            if (Check(ssbo != nullptr, "B-3 行池注册表必须就绪"))
            {
                Check(ssbo->GetRefusedRetirementCount() == refused_row_retirements_baseline,
                      "B-3 完整几何退休流程不得出现行池退休拒绝（上游必须自行归还行段）");
                Check(ssbo->GetRefusedAdmissionCount() == refused_row_admissions_baseline,
                      "B-3 完整几何退休流程不得出现行池准入拒绝（关闭前所有分配都必须可满足）");
            }
        }

        const size_t tracked_before_standalone_close = p.device->GetTrackedObjectCount();
        const uint32_t contributors_before_standalone_close = p.device->GetCloseContributorCount();
        const DeviceCloseReport standalone_close = graphics->Close();
        Check(standalone_close.status == DeviceCloseStatus::Blocked,
              "唯一 GraphicsContext 贡献者不得在设备仍开放提交时独立关闭");
        Check(!graphics->IsClosed(),
              "独立关闭被阻塞时 GraphicsContext 必须保持可重试");
        Check(p.device->GetTrackedObjectCount() == tracked_before_standalone_close,
              "独立关闭阻塞不得退休 GPU 对象");
        Check(p.device->GetCloseContributorCount() == contributors_before_standalone_close,
              "独立关闭阻塞不得注销唯一贡献者");

        delete p.obs_queue;
        p.obs_queue = nullptr;

        const DeviceCloseReport device_close = p.device->Close(DeviceClosePolicy::Default());
        Check(device_close.IsTerminalSuccess(),
              "设备所有者关闭必须建立安全边界并完成贡献者退休");
        Check(graphics->IsClosed(),
              "设备所有者关闭必须收敛唯一 GraphicsContext 贡献者");
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGeometryRetireGPU"));

    Probe p;
    if (!p.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        p.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    RunGeometryRetireGPU(p);

    p.Teardown();
    Check(p.validation_errors == 0u,
          "0 Validation Error：验证层全程（含关闭路径）不得报任何错误");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestGeometryRetireGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestGeometryRetireGPU: %d/%d 项失败 ===", g_failed, g_checks);
    return 1;
}