#include<hgl/scene/module/BufferManager.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <cstdint>



namespace hgl::scene{

GRAPH_MODULE_CONSTRUCT(BufferManager)
{
    // 创建边界：设备仍存活。取得属性寿命令牌后，本模块后续读取用途索引门
    // 不再依赖「设备恰好还没删属性」。
    //
    // 注意：模块是由 `GraphModuleManager::GetOrCreate` 以 `nullptr` 上下文构造、
    // 之后才 `SetGraphicsContext` 挂上的，所以这里通常取不到设备。真正的取得点
    // 是 `OnGraphicsContextChanged`（见其注释）。两处都尝试，先到先得。
    AcquireDeviceAttrLifetime();
}

void BufferManager::AcquireDeviceAttrLifetime()
{
    if (dev_attr_lifetime)
        return;

    if (::hgl::render::vulkan::Device *dev = GetDevice())
        dev_attr_lifetime = ::hgl::render::vulkan::DeviceRuntimeLease(dev->GetDevAttr());
}

void BufferManager::OnGraphicsContextChanged(GraphicsContext *)
{
    AcquireDeviceAttrLifetime();
}

::hgl::render::vulkan::VertexAttribBuffer *BufferManager::CreateVertexAttribBuffer(VkFormat format, uint32_t count, const void *data, ::hgl::render::vulkan::BufferAllocPolicy policy, ::hgl::render::vulkan::SharingMode sharing_mode, const std::source_location &loc)
{
    ::hgl::render::vulkan::Device *device = GetDevice();
    if (!device || !buffer_slots)
        return nullptr;

    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return nullptr;

    ::hgl::render::vulkan::VertexAttribBuffer *vb = device->CreateVertexAttribBuffer(format, count, data, policy, sharing_mode, ::hgl::render::vulkan::BufferUpdateClass::Default, loc);

    if (!vb)
        return nullptr;

    const BufferHandle handle = CommitManagedRegistration(vb);

    if (!handle.IsValid())
    {
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(vb);
        return nullptr;
    }

    return vb;
}

::hgl::render::vulkan::VertexAttribBuffer *BufferManager::CreateVertexAttribBuffer(const ::hgl::render::vulkan::ObjectNameBuilder &name, VkFormat format, uint32_t count, const void *data, ::hgl::render::vulkan::BufferAllocPolicy policy, ::hgl::render::vulkan::SharingMode sharing_mode, const std::source_location &loc)
{
    ::hgl::render::vulkan::Device *device = GetDevice();
    if (!device || !buffer_slots)
        return nullptr;

    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return nullptr;

    ::hgl::render::vulkan::VertexAttribBuffer *vb = device->CreateVertexAttribBuffer(name, format, count, data, policy, sharing_mode, ::hgl::render::vulkan::BufferUpdateClass::Default, loc);

    if (!vb)
        return nullptr;

    const BufferHandle handle = CommitManagedRegistration(vb);

    if (!handle.IsValid())
    {
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(vb);
        return nullptr;
    }

    return vb;
}

#define BUFFER_MANAGER_CREATE_BUFFER(name)    ::hgl::render::vulkan::Buffer *BufferManager::Create##name(const AnsiString &buf_name, VkDeviceSize size, void *data, ::hgl::render::vulkan::SharingMode sharing_mode, const std::source_location &loc) \
                                              {   \
                                                  ::hgl::render::vulkan::Device *device = GetDevice(); \
                                                  if (!device || !buffer_slots) return(nullptr);    \
                                                  if (!buffer_slots->ReserveSlotCapacityForRegistration()) return(nullptr);    \
                                                  ::hgl::render::vulkan::Buffer *buf = device->Create##name(buf_name, size, data, ::hgl::render::vulkan::BufferAllocPolicy::Auto, sharing_mode, ::hgl::render::vulkan::BufferUpdateClass::Default, loc);   \
                                                  if (!buf) return(nullptr);    \
                                                  const ::hgl::BufferHandle handle = CommitManagedRegistration(buf);    \
                                                  if (!handle.IsValid()) { ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf); return(nullptr); }    \
                                                  device->TrackBuffer(buf, #name ":" + buf_name, loc);    \
                                                  return(buf);    \
                                              }

BUFFER_MANAGER_CREATE_BUFFER(UBO)
BUFFER_MANAGER_CREATE_BUFFER(SSBO)
BUFFER_MANAGER_CREATE_BUFFER(INBO)

#undef BUFFER_MANAGER_CREATE_BUFFER

BufferHandle BufferManager::CreateIndexBuffer(const ::hgl::render::vulkan::ObjectNameBuilder &name, ::hgl::render::vulkan::IndexType index_type, uint32_t count, const void *data, ::hgl::render::vulkan::BufferAllocPolicy policy, ::hgl::render::vulkan::SharingMode sharing_mode, const std::source_location &loc)
{
    ::hgl::render::vulkan::Device *device = GetDevice();

    if (!device || !buffer_slots)
        return BufferHandle();

    if (count == 0 || !device->IsSupport(index_type))
        return BufferHandle();

    // 容量预检前移：把可失败的扩容放在 GPU 分配之前，缩小「建了又拆」的窗口。
    // 真正的身份/授权/设备代际准入仍在 ReserveRegistration 里裁决；登记事务内部
    // 的同名调用在容量已够时是空操作（`Reserve` 只在不足时才扩容）。
    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return BufferHandle();

    ::hgl::render::vulkan::IndexBuffer *buf = device->CreateIndexBuffer(name, index_type, count, data, policy, sharing_mode, ::hgl::render::vulkan::BufferUpdateClass::Default, loc);

    if (!buf)
        return BufferHandle();

    // 登记事务（含把提交成功的句柄回填给载荷）统一走 CommitBufferRegistration ——
    // 工厂与测试用的是同一份代码，句柄身份与载荷身份不会各说各话。
    const ::hgl::BufferHandle handle = CommitManagedRegistration(buf);

    if (!handle.IsValid())
    {
        // 登记失败 ⇒ 就地销毁刚建的 GPU 缓冲，绝不留下「已创建但未登记」的半登记。
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf);
        return BufferHandle();
    }

    // 内容来源：IndexBuffer 不保留索引字节，试点（C11/C12）需要可恢复的最新内容。
    // 只在创建时确实提交了数据才捕获；未提交数据必须保持 NoSource，绝不假装可重建。
    const uint32 stride = buf->GetStride();

    // 共享池段（偏移非零或范围大于本缓冲）不得把区段字节当成整条分配的内容。
    if (data && stride != 0 && buf->IsWholeAllocation())
    {
        if (!buf->CaptureContent(data, uint64_t(stride) * uint64_t(count),
                                 buf->GetContentSource().NextVersion()))
            MLogWarningF(SceneModule,"[BufferManager] IBO 内容镜像捕获失败，该缓冲不得无损卸载: count={} stride={}",
                        count, stride);
    }

    return handle;
}

BufferHandle BufferManager::CreateIndexBuffer(::hgl::render::vulkan::IndexType index_type, uint32_t count, const void *data, ::hgl::render::vulkan::BufferAllocPolicy policy, ::hgl::render::vulkan::SharingMode sharing_mode, const std::source_location &loc)
{
    return CreateIndexBuffer(::hgl::render::vulkan::ObjectNameBuilder("IBO"), index_type, count, data, policy, sharing_mode, loc);
}

::hgl::render::vulkan::BufferBorrow BufferManager::BorrowIBO(BufferHandle handle)
{
    if (!buffer_slots || !handle.IsValid())
        return ::hgl::render::vulkan::BufferBorrow();

    ::hgl::render::vulkan::BufferBorrow borrow = ::hgl::render::vulkan::BufferBorrow::Borrow(*buffer_slots, handle);

    if (!borrow.IsValid())
        return ::hgl::render::vulkan::BufferBorrow();

    // 载荷取基类，句柄里没有子类字段：错类型必须在这里拒绝，否则下游的
    // static_cast<IndexBuffer *> 就是把 VertexAttribBuffer/Buffer 当 IBO 用的类型混淆。
    if (borrow->GetBufferKind() != ::hgl::render::vulkan::BufferKind::Index)
        return ::hgl::render::vulkan::BufferBorrow();   // 析构自动归还租约

    return borrow;
}

BufferHandle BufferManager::HandleOfIBO(const ::hgl::render::vulkan::IndexBuffer *buf) const
{
    if (!buffer_slots || !buf)
        return BufferHandle();

    return buffer_slots->FindHandle(buf);
}

// ── 统一退休准入：份额 / 依赖 / 证据各司其职 ────────────────────────────────
//
// 旧实现让六个专用入口各自判份额、通用 Release 与关闭路径绕过份额门，且在有份额
// 时直接丢弃请求。现在所有入口只做两件事：把意图交给生命周期簿（受理即关闭新份额），
// 然后由同一份执行器在「份额归零 + 依赖清零 + 证据可用」后退休。

bool BufferManager::IsQuiesceProven()
{
    if (quiesce_override_active)
        return quiesce_proven_for_testing;

    ::hgl::render::vulkan::Device *device = GetDevice();
    return device && device->IsQuiesceProven();
}

uint32 BufferManager::LiveSharesThunk(void *owner, BufferHandle handle)
{
    const BufferManager *self = static_cast<const BufferManager *>(owner);
    return (self && self->buffer_holders) ? self->buffer_holders->Count(handle) : 0;
}

BufferLifecycleExecute BufferManager::ExecuteRetireThunk(void *owner, BufferHandle handle, void *)
{
    BufferManager *self = static_cast<BufferManager *>(owner);

    if (!self || !self->buffer_retire_ring)
        return BufferLifecycleExecute::Waiting;

    // 与份额发行共用同一边界。拿不到锁 ⇒ 此刻有人正在发行份额，本次不动手：
    // 直接返回 Waiting，下一轮泵动重新数份额。绝不能在发行中途数份额/销毁。
    // 用 TryLock 而非阻塞：销毁载荷会回调 `Release` → 嵌套泵动 → 本函数，
    // 阻塞锁在非递归互斥量上会自锁。
    if (!self->share_gate.TryLock())
        return BufferLifecycleExecute::Waiting;

    struct GateGuard
    {
        hgl::Mutex *mutex = nullptr;

        ~GateGuard()
        {
            if (mutex)
                mutex->Unlock();
        }
    } gate_guard{&self->share_gate};

    // 簿已判过一次；这里再确认，避免「查询与执行之间」被同线程重入改动。
    if (self->HasLiveBufferShares(handle))
        return BufferLifecycleExecute::Waiting;

    const bool quiesce_proven = self->IsQuiesceProven();

    // C03：凭据必须覆盖**本体**的全部在飞用途，而不是「某一帧最近一次提交」。
    //   1) 索引按 BufferObjectHandle 汇合所有命令单元/队列的用途；
    //   2) 免静默只接受 Complete/Empty + 覆盖完整 + 当帧真实提交；
    //   3) 静默已证明时也不得覆盖 Pending/Unknown：设备空闲只说明「此刻没有 GPU
    //      工作」，不能说明某个已录制单元以后不会再提交。
    ::hgl::render::vulkan::BufferOwner *payload = nullptr;

    if (self->InspectPayload(handle, ::hgl::render::vulkan::BufferKind::Unknown, &payload) != PayloadCheck::Ok)
        payload = nullptr;

    // 退休侧必须使用**管理侧证据访问**：外部准入关闭后仍需能闭入/查询/遗忘，
    // 否则「关掉了门」会被误读成「没有用途证据」。
    ::hgl::render::vulkan::ResourceUseIndexAccess index_access = self->AcquireBufferUseIndexForRetirement();
    ::hgl::render::vulkan::ResourceUseIndex *const index = index_access.Get();
    const ::hgl::render::vulkan::ResourceIdentity identity = payload ? payload->GetResourceIdentity() : ::hgl::render::vulkan::ResourceIdentity();

    // 闭入必须已被记录。关闭因容量不足被拒时，该身份仍可能接受新用途，因此
    // 任何「已收敛」的结论都不能作为销毁依据：保持 Waiting，等别的身份退休
    // 触发 Forget 释放槽位后由泵动重试关闭。这里不降级成静默放行。
    if (index && ::hgl::render::vulkan::IsUsableResourceIdentity(identity) && !index->IsIdentityClosed(identity))
        return BufferLifecycleExecute::Waiting;

    ::hgl::render::vulkan::UseIndexReport evidence;

    // `Unindexed` 只表示「从未接线」（无设备且无注入索引）。设备/管理入口存在
    // 但取不到索引 ⇒ 证据不可判定，必须 `Unknown`，静默路径不得据此放行。
    ::hgl::render::vulkan::UseIndexVerdict verdict = self->HasUseIndexWiring() ? ::hgl::render::vulkan::UseIndexVerdict::Unknown
                                                       : ::hgl::render::vulkan::UseIndexVerdict::Unindexed;

    if (index)
        verdict = ::hgl::render::vulkan::IsUsableResourceIdentity(identity) ? index->Query(identity, evidence)
                                                     : ::hgl::render::vulkan::UseIndexVerdict::Unknown;

    // 身份已不在表中（无载荷/错代）：不需要用途推理，交给环按 stale 处理。
    if (!payload)
    {
        switch (self->buffer_retire_ring->RetireQuiesced(handle, quiesce_proven,
                                                         "buffer-lifecycle-no-payload"))
        {
            case BufferRetireRing::RetireResult::Retired:
            case BufferRetireRing::RetireResult::RetiredPendingUses:
                return BufferLifecycleExecute::Retired;

            case BufferRetireRing::RetireResult::RejectedStale:
                return BufferLifecycleExecute::Stale;

            default:
                return BufferLifecycleExecute::Waiting;
        }
    }

    if (!quiesce_proven)
    {
        if (verdict != ::hgl::render::vulkan::UseIndexVerdict::Complete && verdict != ::hgl::render::vulkan::UseIndexVerdict::Empty)
            return BufferLifecycleExecute::Waiting;

        if (!evidence.fully_covered)
            return BufferLifecycleExecute::Waiting;

        // 没有静默证明时只接受**当帧真实提交**的凭据来承载推迟队列；
        // 证据本身来自用途索引，token 只用于让退休队列可被证明完成。
        if (!self->has_pump_token)
            return BufferLifecycleExecute::Waiting;

        switch (self->buffer_retire_ring->RetireDetailed(handle, self->pump_token,
                                                         "buffer-lifecycle-index-complete"))
        {
            case BufferRetireRing::RetireResult::Retired:
            case BufferRetireRing::RetireResult::RetiredPendingUses:
                if (index && ::hgl::render::vulkan::IsUsableResourceIdentity(identity))
                    index->Forget(identity);
                return BufferLifecycleExecute::Retired;

            case BufferRetireRing::RetireResult::RejectedStale:
                return BufferLifecycleExecute::Stale;

            default:
                return BufferLifecycleExecute::Waiting;
        }
    }

    // 静默已证明：仍不得覆盖任何未经所有者没收的用途。
    // 静默只说明「此刻没有 GPU 工作」，不能替代 reset/discard；
    // 只有「索引里已无任何登记用途且覆盖已声明完整」（`Complete`/`Empty`）才可由
    // 静默承载，其余 `Pending`/`Unknown`/`Unindexed` 一律继续等待。
    //
    // `Unindexed` 不再放行：`CommitManagedRegistration` 已为每个托管缓冲声明全量
    // 覆盖，正常路径在用途完成后裁决落回 `Empty`。仍然 `Unindexed` 说明这条身份
    // 没有可判定的覆盖证据（外域、未声明或索引缺失），静默不能替它作证。
    if (verdict != ::hgl::render::vulkan::UseIndexVerdict::Complete && verdict != ::hgl::render::vulkan::UseIndexVerdict::Empty)
        return BufferLifecycleExecute::Waiting;

    switch (self->buffer_retire_ring->RetireQuiesced(handle, true, "buffer-lifecycle-quiesced"))
    {
        case BufferRetireRing::RetireResult::Retired:
        case BufferRetireRing::RetireResult::RetiredPendingUses:
            if (index && ::hgl::render::vulkan::IsUsableResourceIdentity(identity))
                index->Forget(identity);
            return BufferLifecycleExecute::Retired;

        case BufferRetireRing::RetireResult::RejectedStale:
            return BufferLifecycleExecute::Stale;

        default:
            return BufferLifecycleExecute::Waiting;
    }
}

::hgl::render::vulkan::ResourceUseIndexAccess BufferManager::AcquireBufferUseIndex() const
{
    if (buffer_use_index)
        return ::hgl::render::vulkan::ResourceUseIndexAccess(buffer_use_index);

    // 生产：索引随设备实例，命令单元 Begin 时绑定同一个指针。调用方持有租约
    // 期间索引所有者不得析构；租约为空表示设备关闭或不可用。
    //
    // 走构造时取得的寿命令牌，而不是现取 `GetDevAttr()` 裸指针：后者在「读到
    // 指针」与「加寿命引用」之间存在设备关闭的窗口，令牌把那一段窗口一并覆盖。
    return dev_attr_lifetime ? dev_attr_lifetime->AcquireUseIndex()
                             : ::hgl::render::vulkan::ResourceUseIndexAccess();
}

::hgl::render::vulkan::ResourceUseIndexAccess BufferManager::AcquireBufferUseIndexForRetirement() const
{
    if (buffer_use_index)
        return ::hgl::render::vulkan::ResourceUseIndexAccess(buffer_use_index);

    // 管理侧证据访问：不受外部准入 `closing` 限制。退休必须能在关门之后
    // 继续闭入/查询/遗忘，否则「关掉了门」会被误读成「没有在飞用途」。
    // 它仍计入索引的在飞访问，最终销毁控制块前必须全部归还。
    return dev_attr_lifetime ? dev_attr_lifetime->AcquireUseIndexForRetirement()
                             : ::hgl::render::vulkan::ResourceUseIndexAccess();
}

bool BufferManager::HasUseIndexWiring() const
{
    return buffer_use_index != nullptr || static_cast<bool>(dev_attr_lifetime);
}

bool BufferManager::DeclareFullUseCoverage(BufferHandle handle, const char *reason)
{
    if (!buffer_slots || !handle.IsValid())
        return false;

    ::hgl::render::vulkan::BufferOwner *const payload = buffer_slots->PeekForDiagnostics(handle);

    if (!payload || !payload->HasObjectIdentity())
        return false;

    ::hgl::render::vulkan::ResourceUseIndexAccess index_access = AcquireBufferUseIndex();
    ::hgl::render::vulkan::ResourceUseIndex *index = index_access.Get();

    if (!index)
        return false;

    const bool declared = index->DeclareFullCoverage(payload->GetResourceIdentity());

    if (!declared)
        MLogErrorF(SceneModule,"[BufferManager] 声明用途覆盖失败（索引容量？）: {}",
                  reason ? reason : "unspecified");

    return declared;
}

bool BufferManager::CloseUseAdmission(BufferHandle handle)
{
    if (!buffer_slots || !handle.IsValid())
        return true;

    // 闭入是退休流程的一部分：外部准入关闭后仍必须能用管理侧证据访问完成。
    ::hgl::render::vulkan::ResourceUseIndexAccess index_access = AcquireBufferUseIndexForRetirement();
    ::hgl::render::vulkan::ResourceUseIndex *const index = index_access.Get();

    // 有接线却取不到索引 ⇒ 闭入没有发生，不能报告「已关闭」：该身份仍可能
    // 接受新用途，退休必须保持等待（fail-closed）。只有真正从未接线的路径
    // 才按旧语义放行。
    if (!index)
        return !HasUseIndexWiring();

    ::hgl::render::vulkan::BufferOwner *payload = nullptr;

    if (InspectPayload(handle, ::hgl::render::vulkan::BufferKind::Unknown, &payload) != PayloadCheck::Ok || !payload)
        return true;

    if (!payload->HasObjectIdentity())
        return true;

    if (index->CloseIdentity(payload->GetResourceIdentity()))
        return true;

    // 关闭没记下来 ⇒ 该身份仍可能接受新用途，退休必须保持等待。这里不降级成
    // 「静默放行」，也不影响其他身份；泵动会重试，其他身份退休后释放槽位。
    MLogErrorF(SceneModule,"[BufferManager] 关闭用途准入失败（闭入表容量不足？）: handle={}",
              handle.Index());
    return false;
}

::hgl::render::vulkan::UseIndexVerdict BufferManager::QueryBufferUseEvidence(BufferHandle handle, ::hgl::render::vulkan::UseIndexReport &out) const
{
    out = ::hgl::render::vulkan::UseIndexReport();

    ::hgl::render::vulkan::BufferOwner *payload = nullptr;

    if (InspectPayload(handle, ::hgl::render::vulkan::BufferKind::Unknown, &payload) != PayloadCheck::Ok || !payload)
        return ::hgl::render::vulkan::UseIndexVerdict::Unknown;

    if (!payload->HasObjectIdentity())
        return ::hgl::render::vulkan::UseIndexVerdict::Unknown;

    ::hgl::render::vulkan::ResourceUseIndexAccess index_access = AcquireBufferUseIndexForRetirement();
    ::hgl::render::vulkan::ResourceUseIndex *index = index_access.Get();

    if (!index)
        return HasUseIndexWiring() ? ::hgl::render::vulkan::UseIndexVerdict::Unknown : ::hgl::render::vulkan::UseIndexVerdict::Unindexed;

    return index->Query(payload->GetResourceIdentity(), out);
}

BufferHandle BufferManager::CommitManagedRegistration(::hgl::render::vulkan::BufferOwner *payload)
{
    if (!buffer_slots || !buffer_lifecycle)
        return BufferHandle();

    // 先预留记录容量，再发布身份：受理退休时不再分配，析构失败也不会丢责任。
    if (!buffer_lifecycle->Reserve())
        return BufferHandle();

    const BufferHandle handle = ::hgl::render::vulkan::CommitBufferRegistration(*buffer_slots, payload);

    if (!handle.IsValid())
        return handle;

    if (buffer_lifecycle->Register(handle) != BufferLifecycleAccept::Accepted)
    {
        // 记录未能建立 ⇒ 撤销刚提交的登记。句柄尚未交付给任何调用方，不存在
        // 外部持有者；调用方仍持有载荷并负责销毁。
        ::hgl::render::vulkan::BufferOwner *handed = nullptr;
        buffer_slots->ReleaseSlotGuaranteed(handle, handed);
        return BufferHandle();
    }

    // 覆盖声明：本模块创建的全部托管缓冲，其用途要么已经登记、要么根本没有用途。
    // 没有它，「用途完成后没有集合持有」会被判成 `Unindexed`（未知覆盖），
    // 静默退休就只能在放宽证据的前提下收敛。声明失败不撤销登记：此时该身份
    // 会在关闭期如实报告为「覆盖不可判定」，比悄悄放宽判据安全。
    DeclareFullUseCoverage(handle, "managed-registration");

    return handle;
}

BufferManager::PayloadCheck BufferManager::InspectPayload(BufferHandle handle,
                                                          ::hgl::render::vulkan::BufferKind expected_kind,
                                                          ::hgl::render::vulkan::BufferOwner **out_payload) const
{
    if (out_payload)
        *out_payload = nullptr;

    if (!buffer_slots || !handle.IsValid())
        return PayloadCheck::NoPayload;

    if (!buffer_slots->IsAlive(handle))
        return PayloadCheck::NotAlive;

    ::hgl::render::vulkan::BufferOwner *const payload = buffer_slots->PeekForDiagnostics(handle);

    if (!payload)
        return PayloadCheck::NoPayload;

    if (expected_kind != ::hgl::render::vulkan::BufferKind::Unknown && payload->GetBufferKind() != expected_kind)
        return PayloadCheck::WrongKind;

    if (out_payload)
        *out_payload = payload;

    return PayloadCheck::Ok;
}

BufferReleaseStatus BufferManager::LegacyRelease(BufferHandle handle, const char *reason)
{
    if (!buffer_retire_ring || HasLiveBufferShares(handle) || !IsQuiesceProven())
        return BufferReleaseStatus::Failed;

    // 设备静默只证明 GPU 空闲，不能替代 CPU 侧的依赖闭入：仍有依赖者时不得退休，
    // 否则依赖者会拿到一个已被销毁的底层资源。
    //
    // 更关键的是：**没有生命周期的权威就不能证明没有后续依赖**。簿缺失/未绑定
    // 一律 fail-closed，绝不能因为「查不到」就当成「没有依赖者」。
    if (!buffer_lifecycle || !buffer_lifecycle->IsBound() ||
        buffer_lifecycle->HasDependents(handle))
        return BufferReleaseStatus::Failed;

    // 未接线的兼容路径同样不能用「设备空闲」覆盖已登记的用途证据。
    // 没有用途索引就等于没有权威：不能把「查不到」当成「没有用途」。
    // 这是退休取证，必须使用管理侧访问：外部准入在预检门后已关闭。
    ::hgl::render::vulkan::ResourceUseIndexAccess index_access = AcquireBufferUseIndexForRetirement();
    ::hgl::render::vulkan::ResourceUseIndex *const index = index_access.Get();

    if (!index)
        return BufferReleaseStatus::Failed;

    ::hgl::render::vulkan::BufferOwner *payload = nullptr;

    if (InspectPayload(handle, ::hgl::render::vulkan::BufferKind::Unknown, &payload) != PayloadCheck::Ok || !payload)
        return BufferReleaseStatus::Failed;

    const ::hgl::render::vulkan::ResourceIdentity identity = payload->GetResourceIdentity();

    if (!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
        return BufferReleaseStatus::Failed;

    ::hgl::render::vulkan::UseIndexReport evidence;
    const ::hgl::render::vulkan::UseIndexVerdict verdict = index->Query(identity, evidence);

    // `Pending`（仍有录制/在飞/仍可重提交/未由所有者没收的用途）、`Unknown`
    // （不可判定）与 `Unindexed`（没有可判定的覆盖证据）都不得由静默放行。
    if (verdict != ::hgl::render::vulkan::UseIndexVerdict::Complete && verdict != ::hgl::render::vulkan::UseIndexVerdict::Empty)
        return BufferReleaseStatus::Failed;

    switch (buffer_retire_ring->RetireQuiesced(handle, true, reason))
    {
        case BufferRetireRing::RetireResult::Retired:
        case BufferRetireRing::RetireResult::RetiredPendingUses:
        case BufferRetireRing::RetireResult::RejectedStale:   // 身份已死 = 责任已结束
            return BufferReleaseStatus::Released;

        default:
            return BufferReleaseStatus::Failed;
    }
}

BufferReleaseStatus BufferManager::RequestBufferRetirement(BufferHandle handle,
                                                          ::hgl::render::vulkan::BufferKind expected_kind,
                                                          const char *reason)
{
    if (!buffer_slots || !buffer_retire_ring || !handle.IsValid())
        return BufferReleaseStatus::Failed;

    // 域身份先于一切：本表不认识的身份（含另一个上下文的存活句柄）绝不能因为
    // 本表恰好没这个槽位就报告「已释放」——那会让调用方丢掉唯一的退休责任。
    if (handle.Domain() != buffer_slots->GetDomain())
        return BufferReleaseStatus::Failed;

    if (!buffer_slots->IsAlive(handle))
        return BufferReleaseStatus::Released;   // 幂等：本域身份已失效，责任已结束

    // 错类型不得按别的家族退休（否则下游 static_cast 是类型混淆）。
    ::hgl::render::vulkan::BufferOwner *payload = nullptr;

    switch (InspectPayload(handle, expected_kind, &payload))
    {
        case PayloadCheck::NotAlive: return BufferReleaseStatus::Released;  // 幂等
        case PayloadCheck::Ok:       break;
        default:                     return BufferReleaseStatus::Failed;
    }

    // 未登记（外部直连槽表/旧路径）保持接线前的静默门控语义。
    if (!buffer_lifecycle || !buffer_lifecycle->IsRegistered(handle))
        return LegacyRelease(handle, reason);

    const BufferLifecycleAccept accept = buffer_lifecycle->RequestRetirement(handle, this);

    if (accept != BufferLifecycleAccept::Accepted &&
        accept != BufferLifecycleAccept::AlreadyAccepted)
    {
        MLogErrorF(SceneModule,"[BufferManager] retirement intent rejected: status={}",
                  GetBufferLifecycleAcceptName(accept));
        return BufferReleaseStatus::Failed;
    }

    // 受理之后、任何证据查询之前关闭新用途准入：索引锁是「登记用途」与「关闭准入」
    // 的共同线性化点，因此此后 `Query` 得到的结论不会再被新用途推翻。
    CloseUseAdmission(handle);

    // 受理后立即尝试一轮：份额已归零且设备已静默时当轮就能移交退休环；
    // 否则保持 Accepted，由帧边界/关闭泵继续推进。
    PumpBufferRetirement(nullptr, nullptr);

    if (!buffer_slots->IsAlive(handle))
        return BufferReleaseStatus::Released;

    return BufferReleaseStatus::Accepted;
}

BufferReleaseStatus BufferManager::ReleaseIBO(BufferHandle handle)
{
    return RequestBufferRetirement(handle, ::hgl::render::vulkan::BufferKind::Index, "ibo-release");
}

BufferRetireRing::RetireResult BufferManager::RetireIBO(BufferHandle handle,
                                                        const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                                        const char *reason)
{
    return RetireWithCredential(handle, ::hgl::render::vulkan::BufferKind::Index, token, reason);
}

uint32 BufferManager::PumpBufferRetirement(const ::hgl::render::vulkan::GpuSubmissionToken *token,
                                           const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle)
{
    if (!buffer_retire_ring)
        return 0;

    // 份额已归还、身份也已被证明失效的待交接记录不再承担任何责任：顺手清掉，
    // 避免长期占用注册表容量（容量满会让后续 Acquire 失败）。
    if (buffer_holders)
        buffer_holders->ReapStalePendingReturns();

    if (buffer_lifecycle && buffer_lifecycle->IsBound())
    {
        // 关闭中的身份在**任何证据查询之前**完成用途闭入。`BeginClose()` 直接改簿，
        // 不经过 `RequestBufferRetirement`，因此这里统一补一次（幂等）：否则关闭期
        // 仍可能有新用途在 `Query` 之后登记，收敛无法证明。
        buffer_lifecycle->Visit([this](BufferHandle handle, const bool closing)
        {
            if (closing)
                CloseUseAdmission(handle);
        });

        const ::hgl::render::vulkan::GpuSubmissionToken saved_token = pump_token;
        const bool saved_has_token = has_pump_token;

        pump_token     = token ? *token : ::hgl::render::vulkan::GpuSubmissionToken();
        has_pump_token = token && token->IsValid();

        BufferLifecycleDriver driver;
        driver.owner       = this;
        driver.live_shares = &LiveSharesThunk;
        driver.execute     = &ExecuteRetireThunk;

        last_lifecycle_report = buffer_lifecycle->Pump(driver);

        pump_token     = saved_token;
        has_pump_token = saved_has_token;

        // 没有退休意图的最后归还只留下 pending_return 占位：撤销它，否则这个
        // 仍存活、可复用的身份再也拿不到新份额。
        if (buffer_holders)
        {
            buffer_lifecycle->Visit([this](BufferHandle handle, const bool closing)
            {
                if (!closing && buffer_holders->HasPendingReturn(handle))
                    buffer_holders->WithdrawPendingReturn(handle);
            });
        }
    }

    const int released = buffer_retire_ring->Pump(oracle);

    return released > 0 ? static_cast<uint32>(released) : 0;
}

BufferRetireRing::RetireResult BufferManager::RetireWithCredential(BufferHandle handle,
                                                                   ::hgl::render::vulkan::BufferKind expected_kind,
                                                                   const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                                                   const char *reason)
{
    if (!buffer_retire_ring)
        return BufferRetireRing::RetireResult::RejectedQueue;

    // 未登记/未接入的兼容路径：仍须满足管理侧全部 CPU 判定，且不得用一次凭据
    // 推断本体用途已完成。权威缺失 ⇒ 保守拒绝并保留责任（fail-closed）。
    if (!buffer_lifecycle || !buffer_lifecycle->IsRegistered(handle))
    {
        // 外域句柄不是「已死」：它可能正在别的上下文里被使用。报 stale 会让
        // 调用方（凭据簿派发）直接摘条，从此再没有人负责它。
        if (handle.Domain() != (buffer_slots ? buffer_slots->GetDomain() : 0))
            return BufferRetireRing::RetireResult::RejectedEvidence;

        if (!buffer_lifecycle || !buffer_lifecycle->IsBound())
            return BufferRetireRing::RetireResult::RejectedEvidence;

        if (buffer_lifecycle->HasDependents(handle))
            return BufferRetireRing::RetireResult::RejectedDependents;

        if (HasLiveBufferShares(handle))
            return BufferRetireRing::RetireResult::RejectedDependents;

        // 本体用途证据：覆盖完整且无待处理用途才允许带着凭据退休。
        // 没有索引 / 身份不可解析 / 覆盖未完整 一律视为证据不足（fail-closed），
        // 不能把「查不到」当成「没有用途」。
        // 兼容路径同样是退休取证：预检门关闭外部准入后只有管理侧访问可用。
        ::hgl::render::vulkan::ResourceUseIndexAccess index_access = AcquireBufferUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *const index = index_access.Get();

        if (!index)
            return BufferRetireRing::RetireResult::RejectedEvidence;

        ::hgl::render::vulkan::BufferOwner *payload = nullptr;

        if (InspectPayload(handle, expected_kind, &payload) != PayloadCheck::Ok || !payload)
            return BufferRetireRing::RetireResult::RejectedEvidence;

        const ::hgl::render::vulkan::ResourceIdentity identity = payload->GetResourceIdentity();

        if (!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
            return BufferRetireRing::RetireResult::RejectedEvidence;

        ::hgl::render::vulkan::UseIndexReport evidence;
        const ::hgl::render::vulkan::UseIndexVerdict verdict = index->Query(identity, evidence);

        if ((verdict != ::hgl::render::vulkan::UseIndexVerdict::Complete &&
             verdict != ::hgl::render::vulkan::UseIndexVerdict::Empty) ||
            !evidence.fully_covered)
            return BufferRetireRing::RetireResult::RejectedEvidence;

        return buffer_retire_ring->RetireDetailed(handle, token, reason);
    }

    if (buffer_slots)
    {
        ::hgl::render::vulkan::BufferOwner *payload = nullptr;
        const PayloadCheck check = InspectPayload(handle, expected_kind, &payload);

        // 槽位已无载荷 ⇒ 身份确实已死（幂等）。错类型不是：载荷还活着，
        // 只是调用方用错了入口，责任必须保留给真正的所有者。
        if (check == PayloadCheck::NoPayload)
            return BufferRetireRing::RetireResult::RejectedStale;

        if (check != PayloadCheck::Ok)
            return BufferRetireRing::RetireResult::RejectedEvidence;
    }

    const BufferLifecycleAccept accept = buffer_lifecycle->RequestRetirement(handle, this);

    // 受理失败（未登记/外域/无效）同样不是「已死」：责任仍在调用方手里。
    if (accept != BufferLifecycleAccept::Accepted &&
        accept != BufferLifecycleAccept::AlreadyAccepted)
        return BufferRetireRing::RetireResult::RejectedEvidence;

    // 与 Release 路径同一条边界：受理之后先关闭新用途准入，再取证据。
    CloseUseAdmission(handle);

    const ::hgl::render::vulkan::GpuSubmissionToken saved_token = pump_token;
    const bool saved_has_token = has_pump_token;

    pump_token     = token;
    has_pump_token = token.IsValid();

    BufferLifecycleDriver driver;
    driver.owner       = this;
    driver.live_shares = &LiveSharesThunk;
    driver.execute     = &ExecuteRetireThunk;

    last_lifecycle_report = buffer_lifecycle->Pump(driver);

    pump_token     = saved_token;
    has_pump_token = saved_has_token;

    if (buffer_slots && !buffer_slots->IsAlive(handle))
        return BufferRetireRing::RetireResult::Retired;

    // 已受理但仍在等份额/依赖/证据：这是「责任已接管、身份仍有效」，不是
    // 「什么都没发生」。用独立结论表达，避免调用方按拒绝语义继续使用资源。
    return BufferRetireRing::RetireResult::RetirementAccepted;
}

uint32 BufferManager::PendingIBORetirementCount() const
{
    return buffer_retire_ring ? buffer_retire_ring->PendingRetirementCount() : 0;
}

uint32 BufferManager::WaitingIBOBorrowCount() const
{
    return buffer_retire_ring ? buffer_retire_ring->WaitingBorrowCount() : 0;
}

BufferRetireRing::Stats BufferManager::GetIBORetireStats() const
{
    return buffer_retire_ring ? buffer_retire_ring->GetStats() : BufferRetireRing::Stats();
}

void BufferManager::DescribePendingLifecycleBlockers(AnsiString &out) const
{
    if (!buffer_lifecycle)
    {
        out += "[no-lifecycle] ";
        return;
    }

    ::hgl::render::vulkan::ResourceUseIndexAccess index_access = AcquireBufferUseIndexForRetirement();
    ::hgl::render::vulkan::ResourceUseIndex *const index = index_access.Get();

    buffer_lifecycle->Visit(
        [this, index, &out](BufferHandle handle, bool closing)
        {
            out += "h=";
            out += AnsiString::numberOf(handle.Index());
            out += "g=";
            out += AnsiString::numberOf(handle.Generation());
            out += closing ? " closing" : " live";

            if (buffer_holders)
            {
                out += " shares=";
                out += AnsiString::numberOf(buffer_holders->Count(handle));
            }

            ::hgl::render::vulkan::BufferOwner *payload = nullptr;

            if (buffer_slots && InspectPayload(handle, ::hgl::render::vulkan::BufferKind::Unknown, &payload) == PayloadCheck::Ok &&
                payload)
            {
                out += " kind=";
                out += AnsiString::numberOf(static_cast<uint32>(payload->GetBufferKind()));

                const ::hgl::render::vulkan::ResourceIdentity identity = payload->GetResourceIdentity();

                if (!index)
                    out += " verdict=no-index";
                else if (!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
                {
                    out += " verdict=bad-identity obj=";
                    out += payload->HasObjectIdentity() ? "1" : "0";
                }
                else
                {
                    ::hgl::render::vulkan::UseIndexReport report;
                    const ::hgl::render::vulkan::UseIndexVerdict verdict = index->Query(identity, report);

                    out += " verdict=";
                    out += ::hgl::render::vulkan::GetUseIndexVerdictName(verdict);
                    out += report.fully_covered ? " covered" : " uncovered";
                    out += " closed=";
                    out += index->IsIdentityClosed(identity) ? "1" : "0";

                    // 归因：把「谁还持有」一并打出。没有这一步，关闭报告只说
                    // 「Pending」，无法指出是该在哪个所有者的关闭路径收敛。
                    if (verdict != ::hgl::render::vulkan::UseIndexVerdict::Empty)
                        index->DescribeHolders(identity, out);
                }
            }
            else
            {
                out += " no-payload";
            }

            out += "; ";
        });
}

// ── 共享使用权益（阶段 C02 buffer-shares）──────────────────────────────────
//
// 份额只表达「谁还在用」，不拥有载荷、不销毁、也不是完成证据。它在这里唯一的作用
// 是给**全局退休**加一道准入：仍有人在用的缓冲不得因为某一次 Release/Retire 请求
// 就整体退休。真正能否物理销毁仍由退休环的借用计数与提交凭据裁决。

bool BufferManager::AcquireBufferShare(BufferHandle handle, ResourceHolderShare<BufferTag> &out_share)
{
    if (!buffer_holders || !buffer_lifecycle || !handle.IsValid())
        return false;

    // 发行必须与退休执行互斥：否则「退休数到 0 份额 → 本地发行成功 → 退休销毁」
    // 会让消费者持有一份指向已销毁载荷的份额。锁只覆盖这一个短序列。
    hgl::MutexLock gate(&share_gate);

    // 管理侧权威是唯一准入：未登记 / 已受理退休 / 域不匹配一律拒绝。
    if (!buffer_lifecycle->CanAcquireShare(handle))
        return false;

    // 测试同步点：把发行停在「准入已通过、尚未实际发行」的窗口。生产恒为空。
    if (share_issue_barrier)
        share_issue_barrier(share_issue_barrier_user);

    // 上一次「最后一份归还」可能留下一个没有退休意图的占位；它只表示
    // 「已全部归还」，不表示这个身份要退休。撤销后重新发行，避免一个仍存活、
    // 可复用的缓冲永久无法再取得份额。
    if (buffer_holders->HasPendingReturn(handle))
    {
        if (buffer_lifecycle->IsRetireRequested(handle))
            return false;

        buffer_holders->WithdrawPendingReturn(handle);
    }

    if (buffer_holders->Acquire(handle, out_share) != HolderAcquireStatus::Ok)
        return false;

    // `CanAcquireShare` 与 `Acquire` 之间存在窗口：退休可能在两者之间被受理。
    // 拿到份额后必须再确认一次；已受理就立刻归还这份刚发行的权益并拒绝，绝不让
    // 新消费者在已闭入的身份上开始使用。归还若成为最后一份，留下的占位会由
    // 退休泵动作废（因为此时确实有退休意图），不会阻塞收敛。
    if (buffer_lifecycle->IsRetireRequested(handle))
    {
        out_share.Release();
        return false;
    }

    return true;
}

bool BufferManager::HasLiveBufferShares(BufferHandle handle) const
{
    return ::hgl::render::vulkan::BufferRetirementBlockedByShares(buffer_holders, handle);
}

// ── VertexAttribBuffer 句柄入口（与 IBO 共用同一张表和同一个退休环）─────────────────────

::hgl::render::vulkan::BufferBorrow BufferManager::BorrowVertexAttribBuffer(BufferHandle handle)
{
    if (!buffer_slots || !handle.IsValid())
        return ::hgl::render::vulkan::BufferBorrow();

    ::hgl::render::vulkan::BufferBorrow borrow = ::hgl::render::vulkan::BufferBorrow::Borrow(*buffer_slots, handle);

    if (!borrow.IsValid())
        return ::hgl::render::vulkan::BufferBorrow();

    if (borrow->GetBufferKind() != ::hgl::render::vulkan::BufferKind::VertexAttrib)
        return ::hgl::render::vulkan::BufferBorrow();

    return borrow;
}

BufferReleaseStatus BufferManager::ReleaseVertexAttribBuffer(BufferHandle handle)
{
    return RequestBufferRetirement(handle, ::hgl::render::vulkan::BufferKind::VertexAttrib, "vab-release");
}

BufferRetireRing::RetireResult BufferManager::RetireVertexAttribBuffer(BufferHandle handle,
                                                        const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                                        const char *reason)
{
    return RetireWithCredential(handle, ::hgl::render::vulkan::BufferKind::VertexAttrib, token, reason);
}

// ── Buffer（UBO/SSBO/INBO）句柄入口（与 IBO/VertexAttribBuffer 共用同一张表和同一个退休环）──

bool BufferManager::QueryBufferKind(BufferHandle handle, ::hgl::render::vulkan::BufferKind &out_kind) const
{
    out_kind = ::hgl::render::vulkan::BufferKind::Unknown;
    if (!buffer_slots || !handle.IsValid())
        return false;

    ::hgl::render::vulkan::BufferOwner *payload = nullptr;
    if (InspectPayload(handle, ::hgl::render::vulkan::BufferKind::Unknown, &payload) != PayloadCheck::Ok || !payload)
        return false;

    out_kind = payload->GetBufferKind();
    return out_kind != ::hgl::render::vulkan::BufferKind::Unknown;
}

::hgl::render::vulkan::BufferBorrow BufferManager::BorrowDeviceBuffer(BufferHandle handle)
{
    if (!buffer_slots || !handle.IsValid())
        return ::hgl::render::vulkan::BufferBorrow();

    ::hgl::render::vulkan::BufferBorrow borrow = ::hgl::render::vulkan::BufferBorrow::Borrow(*buffer_slots, handle);

    if (!borrow.IsValid())
        return ::hgl::render::vulkan::BufferBorrow();

    if (borrow->GetBufferKind() != ::hgl::render::vulkan::BufferKind::General)
        return ::hgl::render::vulkan::BufferBorrow();

    return borrow;
}

BufferReleaseStatus BufferManager::ReleaseDeviceBuffer(BufferHandle handle)
{
    return RequestBufferRetirement(handle, ::hgl::render::vulkan::BufferKind::General, "device-buffer-release");
}

BufferRetireRing::RetireResult BufferManager::RetireDeviceBuffer(BufferHandle handle,
                                                                 const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                                                 const char *reason)
{
    return RetireWithCredential(handle, ::hgl::render::vulkan::BufferKind::General, token, reason);
}

// ── Device 家族门控访问面 ─────────────────────────────────────────────────────

::hgl::render::vulkan::BufferAddress BufferManager::GetDeviceBufferAddress(BufferHandle handle)
{
    ::hgl::render::vulkan::BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return ::hgl::render::vulkan::BufferAddress();

    ::hgl::render::vulkan::Device *dev = GetDevice();
    if (!dev)
        return ::hgl::render::vulkan::BufferAddress();

    const uint64_t addr = dev->GetBufferDeviceAddress(borrow->GetBuffer());
    return ::hgl::render::vulkan::BufferAddress(addr, borrow.Get());
}

::hgl::render::vulkan::MappedWindow BufferManager::MapDeviceBuffer(BufferHandle handle, VkDeviceSize start, VkDeviceSize size)
{
    ::hgl::render::vulkan::BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return ::hgl::render::vulkan::MappedWindow();

    ::hgl::render::vulkan::Buffer *db = static_cast<::hgl::render::vulkan::Buffer *>(borrow.Get());
    void *ptr = db->Map(start, size);
    if (!ptr)
        return ::hgl::render::vulkan::MappedWindow();

    return ::hgl::render::vulkan::MappedWindow(ptr, size, db);
}

void BufferManager::UnmapDeviceBuffer(BufferHandle handle)
{
    ::hgl::render::vulkan::BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return;

    static_cast<::hgl::render::vulkan::Buffer *>(borrow.Get())->Unmap();
}

bool BufferManager::WriteDeviceBuffer(BufferHandle handle, const void *ptr, uint32_t start, uint32_t size)
{
    ::hgl::render::vulkan::BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return false;

    return static_cast<::hgl::render::vulkan::Buffer *>(borrow.Get())->Write(ptr, start, size);
}

VkBuffer BufferManager::GetDeviceVkBuffer(BufferHandle handle)
{
    ::hgl::render::vulkan::BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return VK_NULL_HANDLE;

    return borrow->GetBuffer();
}

::hgl::render::vulkan::BufferAddress BufferManager::GetDeviceBufferAddressAligned16(BufferHandle handle)
{
    ::hgl::render::vulkan::BufferBorrow borrow = BorrowDeviceBuffer(handle);
    if (!borrow)
        return ::hgl::render::vulkan::BufferAddress();

    ::hgl::render::vulkan::Device *dev = GetDevice();
    if (!dev)
        return ::hgl::render::vulkan::BufferAddress();

    const uint64_t addr = dev->GetBufferDeviceAddressAligned16(borrow->GetBuffer());
    return ::hgl::render::vulkan::BufferAddress(addr, borrow.Get());
}

// ── Indirect 家族门控访问 ─────────────────────────────────────────────────────

::hgl::render::vulkan::BufferBorrow BufferManager::BorrowIndirectBuffer(BufferHandle handle)
{
    if (!buffer_slots || !handle.IsValid())
        return ::hgl::render::vulkan::BufferBorrow();

    ::hgl::render::vulkan::BufferBorrow borrow = ::hgl::render::vulkan::BufferBorrow::Borrow(*buffer_slots, handle);

    if (!borrow.IsValid())
        return ::hgl::render::vulkan::BufferBorrow();

    if (borrow->GetBufferKind() != ::hgl::render::vulkan::BufferKind::Indirect)
        return ::hgl::render::vulkan::BufferBorrow();

    return borrow;
}

VkBuffer BufferManager::GetIndirectVkBuffer(BufferHandle handle)
{
    ::hgl::render::vulkan::BufferBorrow borrow = BorrowIndirectBuffer(handle);
    if (!borrow)
        return VK_NULL_HANDLE;

    return borrow->GetBuffer();
}

::hgl::render::vulkan::BufferAddress BufferManager::GetIndirectBufferAddressAligned16(BufferHandle handle)
{
    ::hgl::render::vulkan::BufferBorrow borrow = BorrowIndirectBuffer(handle);
    if (!borrow)
        return ::hgl::render::vulkan::BufferAddress();

    ::hgl::render::vulkan::Device *dev = GetDevice();
    if (!dev)
        return ::hgl::render::vulkan::BufferAddress();

    const uint64_t addr = dev->GetBufferDeviceAddressAligned16(borrow->GetBuffer());
    return ::hgl::render::vulkan::BufferAddress(addr, borrow.Get());
}

// ── Buffer 通用句柄工厂 ─────────────────────────────────────────────────

BufferHandle BufferManager::CreateDeviceBuffer(const ::hgl::render::vulkan::ObjectNameBuilder &name,
                                               ::hgl::render::vulkan::BufferUsageFlags usage,
                                               VkDeviceSize size,
                                               const void *data,
                                               ::hgl::render::vulkan::BufferAllocPolicy policy,
                                               ::hgl::render::vulkan::SharingMode sm)
{
    ::hgl::render::vulkan::Device *device = GetDevice();
    if (!device || !buffer_slots)
        return BufferHandle();

    if (size == 0)
        return BufferHandle();

    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return BufferHandle();

    ::hgl::render::vulkan::Buffer *buf = device->CreateBuffer(name, usage, size, size, data, policy, sm);
    if (!buf)
        return BufferHandle();

    const ::hgl::BufferHandle handle = CommitManagedRegistration(buf);
    if (!handle.IsValid())
    {
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf);
        return BufferHandle();
    }

    device->TrackBuffer(buf, "Buffer:" + name.ToString(), std::source_location::current());
    return handle;
}

BufferHandle BufferManager::RegisterDeviceBuffer(::hgl::render::vulkan::BufferOwner *buf)
{
    if (!buf || !buffer_slots)
        return BufferHandle();

    if (!buffer_slots->ReserveSlotCapacityForRegistration())
        return BufferHandle();

    return CommitManagedRegistration(buf);
}

// ── 通用 Release：与专用入口共用同一条权威链 ─────────────────────────────────
//
// 旧实现静默时直接 RetireQuiesced、未静默时只 park 不判份额，于是通用入口能绕过
// 份额门、并在 park 失败时丢掉唯一责任。现在所有入口只做「受理意图 + 统一泵动」。

BufferReleaseStatus BufferManager::ReleaseByHandle(BufferHandle handle, ::hgl::render::vulkan::BufferKind expected_kind,
                                                  const char *reason)
{
    return RequestBufferRetirement(handle, expected_kind,
                                   reason ? reason : "buffer-release-by-handle");
}

BufferReleaseStatus BufferManager::Release(::hgl::render::vulkan::BufferOwner *buf)
{
    if (!buf)
        return BufferReleaseStatus::Failed;

    const BufferHandle handle = buf->GetHandle();

    if (!handle.IsValid())
    {
        MLogErrorF(SceneModule,"[BufferManager::Release] 载荷没有托管句柄，拒绝释放；责任仍在调用方");
        return BufferReleaseStatus::Failed;
    }

    const BufferReleaseStatus status =
        RequestBufferRetirement(handle, buf->GetBufferKind(), "buffer-release");

    if (status == BufferReleaseStatus::Failed)
        MLogErrorF(SceneModule,"[BufferManager::Release] 释放请求未被受理，句柄仍由调用方承担");

    return status;
}

}//namespace hgl::scene
