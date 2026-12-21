// TestBufferLifecycleRepair.cpp —— Buffer 托管生命周期专项（B1–B7）行为用例
//
// 判据：用**生产**的槽表/份额/退休簿/生命周期协调器，验证
//   · 托管身份比较必须是单一比较键（相等 ⇔ 全序为 0），托管与非托管不因同址相等；
//   · 退休请求受理后不随业务对象析构丢失，最后一份份额归还只推进**已受理**的请求；
//   · 关闭期不提前失效仍有责任的身份。
//
// 纯 CPU：不创建 GPU 设备。载荷用替身，只置 `buffer_kind`，不触碰 Vulkan API。

#include <hgl/scene/mesh/Primitive.h>
#include <hgl/scene/mesh/GeometryDataBuffer.h>
#include <hgl/render/vulkan/buffer/IndexBuffer.h>
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/GeometryBufferAllocator.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/scene/core/BufferLifecycleBook.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace hgl::scene
{
    /// 测试访问器：只用于构造/析构模块并走生产的「发布前登记」事务。
    struct BufferManagerTestAccess
    {
        static BufferManager *Create(GraphicsContext *gc) { return new BufferManager(gc); }
        static void Destroy(BufferManager *manager) { delete manager; }

        static BufferHandle RegisterManaged(BufferManager *manager, BufferOwner *payload)
        {
            return manager->CommitManagedRegistration(payload);
        }
    };
}

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestBufferLifecycleRepair 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // 只作为「观察指针」参与比较，不解引用。同址三元组是本专项的关键反例。
    IndexBuffer *PointerOf(const uintptr_t value)
    {
        return reinterpret_cast<IndexBuffer *>(value);
    }

    // ── R1：比较键必须同时满足等价与全序 ──────────────────────────────────
    void TestIBOComparisonIdentity()
    {
        constexpr uintptr_t kSameAddress = 0x10000u;

        IndexBuffer *const p = PointerOf(kSameAddress);

        auto make_handle = [](const uint64 domain, const uint32 index, const uint32 generation)
        {
            BufferHandle::SlotRef slot;
            slot.index      = index;
            slot.generation = generation;
            return BufferHandle::Make(domain, slot);
        };

        const BufferHandle domain_a = make_handle(0x5101ull, 3u, 7u);
        const BufferHandle domain_b = make_handle(0x5102ull, 3u, 7u);

        GeometryDataBuffer a(0u, p, nullptr, domain_a);
        GeometryDataBuffer b(0u, p, nullptr, domain_b);
        GeometryDataBuffer c(0u, p, nullptr, BufferHandle());

        // 同槽同代、仅域不同：完整身份不同 ⇒ 不相等，且全序必须为不等。
        Check(!(a == b), "R1 跨域同槽同代的两个托管身份不得相等");
        Check((a <=> b) != 0, "R1 跨域同槽同代的全序必须为不等（与 == 一致）");

        // 托管与非托管即使地址相同也不得相等（否则等价关系不传递）。
        Check(!(a == c), "R1 托管与非托管即使同址也不得相等");
        Check((a <=> c) != 0, "R1 托管与非托管同址的全序必须为不等");
        Check(!(c == b), "R1 非托管与托管即使同址也不得相等");
        Check(!(a == c && c == b) || (a == b),
              "R1 相等关系必须传递（同址不得让非托管成为桥梁）");

        // 全序自洽：反对称 + 相等 ⇔ 全序 0。
        const std::strong_ordering ab = a <=> b;
        const std::strong_ordering ba = b <=> a;

        Check((ab < 0) == (ba > 0) && (ab > 0) == (ba < 0),
              "R1 两个方向的排序结论必须相反（反对称）");
        Check((a == b) == ((a <=> b) == 0),
              "R1 相等与全序 0 必须同一结论");

        GeometryDataBuffer same(0u, p, nullptr, domain_a);
        Check(a == same && (a <=> same) == 0,
              "R1 完整身份相同的两个托管缓冲必须相等且全序为 0");

        // 同域、同槽位、换代际 ⇒ 不同身份。
        const BufferHandle generation_next = make_handle(0x5101ull, 3u, 8u);
        GeometryDataBuffer rebuilt(0u, p, nullptr, generation_next);
        Check(!(a == rebuilt), "R1 同址重建的新代际不得与旧身份相等");
        Check((a <=> rebuilt) != 0, "R1 同址重建的新代际全序必须为不等");

        // 同域、同代际、不同槽位 ⇒ 不同身份。
        const BufferHandle slot_next = make_handle(0x5101ull, 4u, 7u);
        GeometryDataBuffer other_slot(0u, p, nullptr, slot_next);
        Check(!(a == other_slot), "R1 同域不同槽位不得相等");

        // 非托管路径仍按指针比较：同址必须相等，异址必须可排序。
        GeometryDataBuffer p1(0u, p, nullptr, BufferHandle());
        GeometryDataBuffer p2(0u, p, nullptr, BufferHandle());
        GeometryDataBuffer p3(0u, PointerOf(kSameAddress + 0x100u), nullptr, BufferHandle());

        Check(p1 == p2 && (p1 <=> p2) == 0,
              "R1 两个非托管同址缓冲必须相等且全序为 0");
        Check(!(p1 == p3), "R1 两个非托管异址缓冲不得相等");
        Check((p1 <=> p3) != 0, "R1 两个非托管异址缓冲全序必须为不等");
    }

    // ── 生命周期行为夹具（纯 CPU，生产槽表/份额/退休环/生命周期簿）──────────
    struct LifecycleFakeBuffer : BufferOwner
    {
        int *destroy_counter = nullptr;

        LifecycleFakeBuffer(const BufferKind kind, int *counter)
            : destroy_counter(counter)
        {
            buffer_kind = kind;
        }

        ~LifecycleFakeBuffer() override
        {
            if (destroy_counter)
                ++*destroy_counter;
        }
    };

    /**
     * 载荷所有权的唯一分配点（同 C03 夹具）：生产侧用 `delete` 销毁 BufferOwner，
     * 夹具必须同口径创建后移交。受管销毁钩子的替换见 p5-fix-destroy-hook。
     */
    static LifecycleFakeBuffer * NewLifecyclePayload(const BufferKind kind, int *counter)
    {
        return new LifecycleFakeBuffer(kind, counter);
    }

    struct LifecycleFixture
    {
        BufferSlotMap               slots;
        DeferredRetirementQueue     retirement_queue;
        BufferRetireRing            ring;
        ResourceHolderRegistry<BufferTag> holders;
        ResourceDependencyGraph     graph;
        BufferLifecycleBook         book;
        ResourceUseIndex            use_index;   ///< C03 用途证据：旧路径同样需要它才能判定
        BufferManager              *manager = nullptr;

        uint64 domain = 0;

        LifecycleFixture()
            : ring(slots, retirement_queue, false)
        {
        }

        ~LifecycleFixture()
        {
            if (manager)
                BufferManagerTestAccess::Destroy(manager);
        }

        bool Init()
        {
            domain = GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));

            if (domain == 0 || !slots.BindDomain(domain))
                return false;

            if (!book.Bind(graph, domain))
                return false;

            manager = BufferManagerTestAccess::Create(nullptr);

            if (!manager)
                return false;

            manager->SetBufferSlots(&slots);
            manager->SetBufferRetireRing(&ring);
            manager->SetBufferHolders(&holders);
            manager->SetBufferLifecycle(&book);
            manager->SetBufferUseIndexForTesting(&use_index);
            return true;
        }

        BufferHandle Register(BufferOwner *payload)
        {
            return BufferManagerTestAccess::RegisterManaged(manager, payload);
        }
    };

    // ── R2：请求受理后不随调用者消失；份额门对所有入口一致 ─────────────────
    void TestRetirementIntentSurvives()
    {
        LifecycleFixture f;

        if (!Check(f.Init(), "R2 夹具必须初始化成功"))
            return;

        int destroyed = 0;

        LifecycleFakeBuffer *const payload =
            NewLifecyclePayload(BufferKind::Index, &destroyed);
        const BufferHandle handle = f.Register(payload);

        Check(handle.IsValid() && f.book.IsRegistered(handle),
              "R2 句柄交付前必须建立生命周期记录");
        Check(f.slots.IsAlive(handle), "R2 登记后身份必须存活");

        ResourceHolderShare<BufferTag> first, second;

        Check(f.manager->AcquireBufferShare(handle, first),
              "R2 第一个消费者必须能取得份额");
        Check(f.manager->AcquireBufferShare(handle, second),
              "R2 第二个消费者必须能独立取得份额");

        // 仍有份额时请求释放：必须**受理**（而不是丢弃），身份不得立即失效。
        Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Accepted,
              "R2 仍有份额时释放必须被受理为 Accepted");
        Check(f.book.IsRetireRequested(handle), "R2 受理后必须关闭新份额准入");
        Check(f.slots.IsAlive(handle), "R2 受理不等于身份失效");
        Check(destroyed == 0, "R2 受理绝不销毁载荷");

        ResourceHolderShare<BufferTag> late;

        Check((f.manager->AcquireBufferShare(handle, late) == false),
              "R2 受理后新消费者必须被拒绝");
        Check(!f.book.IsRetireRequested(late.GetHandle()),
              "R2 被拒的发行不得产生任何记录");

        // 消费一份：仍不足以免除责任。
        Check(first.Release() == HolderReleaseStatus::Released,
              "R2 非最后一份归还只归还自己的份额");

        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(f.slots.IsAlive(handle), "R2 仍有份额时泵动不得失效身份");
        Check(destroyed == 0, "R2 仍有份额时不得销毁");
        Check(f.book.PendingCount() == 1u, "R2 责任必须留在生命周期簿内");

        // 最后一份归还；未证明静默且无凭据 ⇒ 只能等待，绝不销毁。
        Check(second.Release() == HolderReleaseStatus::ReleasedLast,
              "R2 最后一份归还必须报告 ReleasedLast");

        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "R2 无静默/无凭据时执行器必须保留责任");
        Check(f.book.PendingCount() == 1u, "R2 证据不足时记录不得丢失");

        // 设备级静默已证明 ⇒ 当轮收敛，且恰好销毁一次。
        f.manager->SetQuiesceProvenForTesting(true);
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(!f.slots.IsAlive(handle), "R2 证据到齐后身份必须失效");
        Check(destroyed == 1, "R2 证据到齐后必须恰好销毁一次");
        Check(f.book.IsClean(), "R2 收敛后生命周期簿不得残留记录");

        // 幂等：重复释放不得再销毁。
        Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Released,
              "R2 已失效身份的重复释放是幂等成功");
        Check(destroyed == 1, "R2 重复释放不得二次销毁");
    }

    // ── R3：最后一份归还≠退休；没有请求时必须允许再次发行 ──────────────────
    void TestLastReturnDoesNotRetire()
    {
        LifecycleFixture f;

        if (!Check(f.Init(), "R3 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        LifecycleFakeBuffer *const payload =
            NewLifecyclePayload(BufferKind::Index, &destroyed);
        const BufferHandle handle = f.Register(payload);

        {
            ResourceHolderShare<BufferTag> share;
            Check(f.manager->AcquireBufferShare(handle, share),
                  "R3 初始消费者必须取得份额");
        }

        // 通用归还（无退休请求）只留下 pending_return 占位。
        Check(f.holders.HasPendingReturn(handle),
              "R3 最后一份归还必须留下待交接占位");
        Check(!f.book.IsRetireRequested(handle),
              "R3 仅归还份额不得自动产生退休意图");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "R3 仅归还份额绝不销毁");

        // 仍存活、可复用 ⇒ 必须能重新取得份额，而不是被占位永久挡住。
        ResourceHolderShare<BufferTag> again;

        Check(f.manager->AcquireBufferShare(handle, again),
              "R3 没有退休意图时最后归还不得阻止再次发行");
        Check(!f.holders.HasPendingReturn(handle),
              "R3 再次发行必须撤销无效的待交接占位");

        // 真正请求退休后，才允许在证据到齐时收敛。
        again.Release();
        Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Accepted,
              "R3 显式退休请求必须被受理");

        f.manager->SetQuiesceProvenForTesting(true);
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(destroyed == 1 && !f.slots.IsAlive(handle),
              "R3 已请求退休的身份必须最终收敛且恰好销毁一次");
    }

    // ── R4：通用入口同样受份额与类型门约束 ─────────────────────────────────
    void TestUnifiedEntryGates()
    {
        LifecycleFixture f;

        if (!Check(f.Init(), "R4 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        LifecycleFakeBuffer *const payload =
            NewLifecyclePayload(BufferKind::Index, &destroyed);
        const BufferHandle handle = f.Register(payload);

        ResourceHolderShare<BufferTag> share;
        Check(f.manager->AcquireBufferShare(handle, share),
              "R4 取得份额");

        // 通用入口不再绕过份额门：受理意图，但不得当轮销毁。
        Check(f.manager->ReleaseByHandle(payload->GetHandle(), payload->GetBufferKind(), "test-repair") == BufferReleaseStatus::Accepted,
              "R4 通用 Release 必须同样受理意图");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "R4 通用 Release 不得绕过份额门");

        // 错类型入口拒绝，且一字未改。
        Check(f.manager->ReleaseVertexAttribBuffer(handle) == BufferReleaseStatus::Failed,
              "R4 IBO 句柄不得从 VertexAttribBuffer 入口退休");
        Check(f.manager->ReleaseDeviceBuffer(handle) == BufferReleaseStatus::Failed,
              "R4 IBO 句柄不得从 Device 入口退休");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "R4 错类型拒绝必须一字未改");

        // 没有托管句柄的载荷必须拒绝，而不是假装受理。
        LifecycleFakeBuffer orphan(BufferKind::Index, &destroyed);
        Check(f.manager->ReleaseByHandle(orphan.GetHandle(), orphan.GetBufferKind(), "test-repair") == BufferReleaseStatus::Failed,
              "R4 未托管载荷的释放必须拒绝");

        share.Release();
        f.manager->SetQuiesceProvenForTesting(true);
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(destroyed == 1, "R4 证据到齐后必须恰好销毁一次");
    }

    // ── R5：依赖者未解除时不得退休；解除后自动收敛 ──────────────────────────
    void TestDependencyBlocks()
    {
        LifecycleFixture f;

        if (!Check(f.Init(), "R5 夹具必须初始化成功"))
            return;

        int target_destroyed = 0;
        int dependent_destroyed = 0;

        LifecycleFakeBuffer *const target =
            NewLifecyclePayload(BufferKind::Index, &target_destroyed);
        LifecycleFakeBuffer *const dependent =
            NewLifecyclePayload(BufferKind::Index, &dependent_destroyed);

        const BufferHandle target_handle    = f.Register(target);
        const BufferHandle dependent_handle = f.Register(dependent);

        Check(f.graph.Add(ResourceRef::Of(dependent_handle), ResourceRef::Of(target_handle),
                          "lifecycle-repair-test"),
              "R5 依赖边必须登记成功");

        Check(f.manager->ReleaseIBO(target_handle) == BufferReleaseStatus::Accepted,
              "R5 有依赖者时仍必须受理退休意图");

        f.manager->SetQuiesceProvenForTesting(true);
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(f.slots.IsAlive(target_handle) && target_destroyed == 0,
              "R5 依赖未解除时不得失效/销毁");

        Check(f.graph.Remove(ResourceRef::Of(dependent_handle), ResourceRef::Of(target_handle)),
              "R5 依赖边必须可撤销");

        // 依赖者的身份本身仍存活；仅解除边即可让目标收敛。
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(!f.slots.IsAlive(target_handle) && target_destroyed == 1,
              "R5 依赖解除后目标必须收敛且恰好销毁一次");

        Check(f.manager->ReleaseIBO(dependent_handle) == BufferReleaseStatus::Released,
              "R5 依赖者自身可独立退休");
        Check(dependent_destroyed == 1, "R5 依赖者必须恰好销毁一次");
        Check(f.book.IsClean(), "R5 全部收敛后不得残留记录");
    }

    // ── R6：关闭期不得提前失效仍有份额的身份；归还后收敛 ────────────────────
    void TestCloseKeepsLiveShares()
    {
        LifecycleFixture f;

        if (!Check(f.Init(), "R6 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        LifecycleFakeBuffer *const payload =
            NewLifecyclePayload(BufferKind::Index, &destroyed);
        const BufferHandle handle = f.Register(payload);

        ResourceHolderShare<BufferTag> share;
        Check(f.manager->AcquireBufferShare(handle, share),
              "R6 取得份额");

        f.manager->SetQuiesceProvenForTesting(true);
        f.book.BeginClose();

        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "R6 关闭中仍有消费者时不得失效/销毁");
        Check(f.book.PendingCount() == 1u, "R6 关闭阻塞必须保留责任");

        share.Release();
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(!f.slots.IsAlive(handle) && destroyed == 1,
              "R6 消费者归还后关闭必须收敛");
        Check(f.book.IsClean(), "R6 收敛后不得残留记录");
    }

    // ── R8：份额发行失败必须可撤销，且不得留半状态 ──────────────────────────
    void TestShareAcquireFailureRollback()
    {
        LifecycleFixture f;

        if (!Check(f.Init(), "R8 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        LifecycleFakeBuffer *const payload =
            NewLifecyclePayload(BufferKind::Index, &destroyed);
        const BufferHandle handle = f.Register(payload);

        // 让发行必然因容量失败：这正是几何创建后「取份额失败」的等价路径。
        Check(f.holders.SetCapacityLimitForTesting(0),
              "R8 前置：份额上限必须可收紧");

        ResourceHolderShare<BufferTag> share;

        Check(f.manager->AcquireBufferShare(handle, share) == false,
              "R8 容量不足时发行必须失败");
        Check(f.holders.LiveShareCount() == 0u,
              "R8 发行失败不得改变任何计数");

        // 创建方失败后必须能撤销：受理成功才允许丢弃句柄。
        f.manager->SetQuiesceProvenForTesting(true);

        Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Released,
              "R8 创建撤销必须被受理并能收敛");
        Check(destroyed == 1 && !f.slots.IsAlive(handle),
              "R8 撤销必须恰好销毁一次");

        Check(f.holders.SetCapacityLimitForTesting(
                  ResourceHolderRegistry<BufferTag>::kDefaultCapacity),
              "R8 事后必须能恢复份额上限");
    }

    // ── R7：未登记的旧路径保持 fail-closed，不冒充已受理 ────────────────────
    void TestUnregisteredLegacyGate()
    {
        LifecycleFixture f;

        if (!Check(f.Init(), "R7 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        LifecycleFakeBuffer *const payload =
            NewLifecyclePayload(BufferKind::Index, &destroyed);

        // 绕过生命周期簿直接登记（模拟旧路径/外部直连槽表）。
        const BufferHandle handle = CommitBufferRegistration(f.slots, payload);

        Check(handle.IsValid() && !f.book.IsRegistered(handle),
              "R7 前置：旧路径身份不在生命周期簿内");

        Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Failed,
              "R7 未证明静默时旧路径必须拒绝且不接管");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "R7 拒绝后必须一字未改");

        f.manager->SetQuiesceProvenForTesting(true);

        // 未声明覆盖的旧路径（绕过托管登记）没有任何用途证据，静默也不能替它作证：
        // 必须保持 fail-closed，不得作为「已受理 / 已释放」。
        Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Failed,
              "R7 静默已证明时未声明覆盖的旧路径仍必须拒绝（无证据不得销毁）");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "R7 旧路径拒绝后必须保留载荷与身份");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferLifecycleRepair"));

    TestIBOComparisonIdentity();
    TestRetirementIntentSurvives();
    TestLastReturnDoesNotRetire();
    TestUnifiedEntryGates();
    TestDependencyBlocks();
    TestCloseKeepsLiveShares();
    TestShareAcquireFailureRollback();
    TestUnregisteredLegacyGate();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestBufferLifecycleRepair: %d 项失败 / %d 项检查 ===",
                  g_failed, g_passed + g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestBufferLifecycleRepair: %d 项全部通过 ===", g_passed);
    return 0;
}

