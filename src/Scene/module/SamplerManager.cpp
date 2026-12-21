#include <hgl/scene/module/SamplerManager.h>
#include <hgl/render/vulkan/Device.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <cstdint>



namespace hgl::scene{

GRAPH_MODULE_CONSTRUCT(SamplerManager)
{
    // 每个管理器是一张独立的采样器身份表：上下文/设备重建后旧句柄必然失效，
    // 而不是在同址新表里静默命中（旧实现用无代际的整数 id，重登后旧 id 会复现）。
    sampler_slots.BindDomain(
        GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Sampler)));
}

SamplerManager::~SamplerManager()
{
    // Release() 已一次完成「准入关闭 + 无借用载荷回收」；此处只剩违约收尾。
    Release();

    // 析构兜底：仍有借用在手（违约收尾）时强制关闭域，避免设备关闭时采样器泄漏。
    // 借出载荷无法在此销毁（借用方仍可能读），按 fail-closed 保留而不是 UAF。
    if (sampler_slots.BorrowedSlotCount() > 0)
    {
        MLogWarningF(SceneModule,"[SamplerManager] 析构时仍有 {} 个借用在手，强制关闭采样器域",
                   sampler_slots.BorrowedSlotCount());

        sampler_slots.CloseDomain();
    }
}

::hgl::render::vulkan::Sampler *SamplerManager::CreateSampler(VkSamplerCreateInfo *sci)
{
    auto dev = GetDevice();

    if (!dev)
        return nullptr;

    // sci 为 nullptr 时由设备侧使用其默认预设：本层不注入任何默认值，
    // 保证「预设行为不变」（调用方给什么就用什么）。
    // TrackObject 已在设备侧单点完成（c22-sampler），此处不再补登。
    ::hgl::render::vulkan::Sampler *sampler = dev->CreateSampler(sci);

    if (!sampler)
        return nullptr;

    // 登记失败要回滚：否则采样器已创建却无人持有，泄漏一个 VkSampler。
    const SamplerHandle handle = sampler_slots.Acquire(sampler);

    if (!handle.IsValid())
    {
        delete sampler;
        return nullptr;
    }

    return sampler;
}

bool SamplerManager::Release(::hgl::render::vulkan::Sampler *s)
{
    if (!s)
        return false;

    const SamplerHandle handle = sampler_slots.FindHandle(s);

    // 不在本管理器内（或已交还）：不越权销毁他人的对象。
    if (!handle.IsValid())
        return false;

    ::hgl::render::vulkan::Sampler *payload = nullptr;

    switch (sampler_slots.ReleaseSlot(handle, payload))
    {
        case SamplerSlotMap::ReleaseResult::Released:
            // 身份已失效且无借用 ⇒ 当场销毁，与「归还即销毁」的旧语义一致。
            delete payload;
            return true;

        case SamplerSlotMap::ReleaseResult::DeferredUses:
            // 身份已失效，载荷等借用归还后由 DrainDeferredDestroy 收割。
            return true;

        default:
            return false;
    }
}

void SamplerManager::DrainDeferredDestroy()
{
    ValueArray<::hgl::render::vulkan::Sampler *> pending;

    sampler_slots.TakePendingReleased(pending);

    for (int i = 0; i < pending.GetCount(); ++i)
        delete pending[i];
}

SamplerSlotMap::CloseResult SamplerManager::CloseAll(SamplerSlotMap::CloseBlockers *out_blockers)
{
    ValueArray<::hgl::render::vulkan::Sampler *> alive;

    const SamplerSlotMap::CloseResult result =
        sampler_slots.TryCloseAndTakeAlive(alive, nullptr, out_blockers);

    // 三种结论下 `alive` 都可能非空：无论是否被借用阻塞，都必须处置它。
    for (int i = 0; i < alive.GetCount(); ++i)
        delete alive[i];

    return result;
}

void SamplerManager::Release()
{
    SamplerSlotMap::CloseBlockers blockers;

    const SamplerSlotMap::CloseResult result = CloseAll(&blockers);

    if (result == SamplerSlotMap::CloseResult::BlockedByUses)
    {
        // 借用中的载荷已在归还时进入 pending_released；此处如实报出，不假装干净。
        MLogWarningF(SceneModule,"[SamplerManager] 关闭时仍有 {} 个采样器被借用、{} 个待回收；余下载荷按 fail-closed 保留（不 UAF，仅关停期泄漏）",
                   blockers.borrow_slots,
                   sampler_slots.PendingReleaseCount());
    }

    // 借用若已在此前归还，pending_released 里可能有可收割载荷。
    DrainDeferredDestroy();
}

}//namespace hgl::scene
