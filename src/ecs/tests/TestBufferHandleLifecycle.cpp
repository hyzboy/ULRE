// TestBufferHandleLifecycle.cpp —— rhp-buffer-owner：IBO 生产所有权迁入 Buffer 句柄表
//
// 判据分两类：
//   1) 结构契约（编译期）：分配契约与 BufferManager 的 IBO 入口一律返回 `BufferHandle`，
//      载荷取基类 `BufferOwner`（VertexAttribBuffer / Buffer / 间接缓冲后续共用同一张表），
//      句柄表的寿命归 `GraphicsContext`（值成员 + 非拥有指针挂接）。
//   2) 生命周期行为（运行期，纯 CPU、无需设备）：在**生产同一个** `BufferSlotMap`
//      类型上验证唯一所有权、失败不留半登记、借用阻塞准入关闭、DeferredUses 推迟
//      回收、失效句柄拒绝、错子类拒绝、设备换代拒绝，以及「共享 IBO 只销毁一次」。
//   3) 身份同源（运行期，BO-17）：登记事务收敛到 `CommitBufferRegistration` 一处，
//      生产工厂与测试调用同一份代码；提交成功即把句柄与代际回填载荷、并盖进存活令牌，
//      于是视图的绑定复核能真正区分「未登记 / 已登记 / 同址重建 / 已销毁」四态。
//
// 为什么用替身载荷：真实 `IndexBuffer` 的构造必须有 Vulkan 设备与 GPU 分配，
// 而本步要判定的是**所有权与身份纪律**，与 GPU 无关。替身只置 `buffer_kind`，
// 基类的 VkBuffer / DeviceMemory / staged_source 全为空 ⇒ 析构不触碰任何 Vulkan API。
// 表、域、借用、三态释放全部是生产实现本身，不是试点专用的另一套注册表。
//
// 运行：`TestBufferHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/render/vulkan/GeometryBufferAllocator.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/buffer/BufferAccess.h>
#include <hgl/render/vulkan/buffer/BufferView.h>
#include <hgl/render/vulkan/buffer/TypedArrayView.h>
#include <hgl/render/vulkan/buffer/IndexBuffer.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/geo/GeometryBufferPool.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/thread/Thread.h>

#include "TestThreadTeardown.h"
#include <hgl/type/ValueArray.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>
#include <new>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using hgl::test::StopThreadOrExit;
using namespace hgl::scene;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestBufferHandleLifecycle 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── 结构契约（编译期）────────────────────────────────────────────────
    static_assert(BufferHandle::Kind == ResourceKind::Buffer,
                  "rhp-buffer-owner BufferHandle 的 kind 必须是 Buffer");

    static_assert(std::is_same_v<BufferSlotMap, GenerationalSlotMap<BufferTag, BufferOwner>>,
                  "rhp-buffer-owner 句柄表载荷必须取基类 BufferOwner（各 Buffer 子类共用一张表）");

    static_assert(std::is_base_of_v<BufferOwner, IndexBuffer>,
                  "rhp-buffer-owner IndexBuffer 必须是 BufferOwner 的子类");

    static_assert(std::is_same_v<decltype(((GeometryBufferAllocator *)nullptr)->CreateAllocatorIndexBuffer(
                                     IndexType::U32, 0u, nullptr)),
                                 BufferHandle>,
                  "rhp-buffer-owner 分配契约的 IBO 入口必须返回句柄，不得回吐裸指针");

    static_assert(std::is_same_v<decltype(((GeometryBufferAllocator *)nullptr)->BorrowAllocatorIndexBuffer(
                                     BufferHandle())),
                                 BufferBorrow>,
                  "rhp-buffer-owner 取 IBO 载荷必须经带租约的借用");

    static_assert(std::is_same_v<decltype(((GeometryBufferAllocator *)nullptr)->ReleaseAllocatorIndexBuffer(
                                     BufferHandle())),
                                 bool>,
                  "rhp-buffer-owner 归还 IBO 必须可判定（仍有借用时不销毁）");

    static_assert(std::is_same_v<decltype(((BufferManager *)nullptr)->CreateIndexBuffer(IndexType::U32, 0u)),
                                 BufferHandle>,
                  "rhp-buffer-owner BufferManager 的 IBO 创建入口必须返回句柄");

    static_assert(std::is_same_v<decltype(((BufferManager *)nullptr)->ReleaseIBO(BufferHandle())),
                                 BufferReleaseStatus>,
                  "IBO 释放必须区分 Released/Accepted/Failed（请求受理不等于身份失效）");

    static_assert(std::is_same_v<decltype(((BufferManager *)nullptr)->GetBufferSlots()), BufferSlotMap *>,
                  "rhp-buffer-owner 模块只持有非拥有的句柄表指针");

    static_assert(std::is_same_v<decltype(((GraphicsContext *)nullptr)->GetBufferSlots()), BufferSlotMap *>,
                  "rhp-buffer-owner 句柄表的所有者是 GraphicsContext");

    static_assert(std::is_same_v<decltype(((const GraphicsContext *)nullptr)->GetBufferHandleDomain()), uint64>,
                  "rhp-buffer-owner Buffer 域身份必须可被外部普查");

    static_assert(std::is_same_v<decltype(((GeometryBufferPool *)nullptr)->GetIBO()), IndexBuffer *>,
                  "rhp-buffer-owner GeometryBufferPool 对外仍是观察指针（所有权在句柄表/自持路径里）");

    // ── 替身载荷：只置子类判别位，不触碰任何 Vulkan 对象 ──────────────────
    struct FakeBuffer : public BufferOwner
    {
        int *destroy_counter;

        FakeBuffer(const BufferKind kind, int *counter) : destroy_counter(counter)
        {
            buffer_kind = kind;
        }

        ~FakeBuffer() override
        {
            if (destroy_counter)
                ++(*destroy_counter);
        }
    };

    // 生产登记事务本身：与 `BufferManager::CreateIndexBuffer` 调用的是同一个函数，不是副本。
    BufferHandle Register(BufferSlotMap &map, BufferOwner *payload)
    {
        return CommitBufferRegistration(map, payload);
    }

    uint64 g_next_context_id = 1;

    bool BindDeviceDomain(BufferSlotMap &map, const uint64 device_generation)
    {
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::Device(ResourceKind::Buffer, g_next_context_id++, device_generation));

        if (domain == 0 || !map.BindDomain(domain))
            return false;

        return map.BindDeviceGeneration(device_generation);
    }

    // 与生产 `BufferManager::BorrowIBO` 同构的子类核对：句柄有效但载荷不是 IBO ⇒ 空借用。
    BufferBorrow BorrowIndexOnly(BufferSlotMap &map, const BufferHandle handle)
    {
        BufferBorrow borrow(map, handle);

        if (borrow && borrow->GetBufferKind() != BufferKind::Index)
            return BufferBorrow();

        return borrow;
    }

    // ── 1. 子类判别位：未迁移的子类必须诚实地保持 Unknown ─────────────────
    void TestBufferKindDiscriminator()
    {
        int destroyed = 0;

        FakeBuffer index_buffer(BufferKind::Index, &destroyed);
        FakeBuffer vertex_buffer(BufferKind::VertexAttrib, &destroyed);
        FakeBuffer unknown_buffer(BufferKind::Unknown, &destroyed);

        Check(index_buffer.GetBufferKind() == BufferKind::Index, "BO-1 IBO 判别位必须是 Index");
        Check(vertex_buffer.GetBufferKind() == BufferKind::VertexAttrib, "BO-1 VertexAttribBuffer 判别位必须是 VertexAttrib");
        Check(unknown_buffer.GetBufferKind() == BufferKind::Unknown, "BO-1 未迁移子类必须保持 Unknown");
        Check(BufferKind::Unknown != BufferKind::Index, "BO-1 Unknown 不得与 Index 混淆");
    }

    // ── 2. 唯一所有权与句柄往返 ───────────────────────────────────────────
    void TestUniqueOwnershipAndRoundTrip()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 7), "BO-2 DeviceBound 域必须登记成功");
        Check(map.GetDeviceGeneration() == 7, "BO-2 设备代际必须完整写入本表");

        int destroyed = 0;
        FakeBuffer *first = new FakeBuffer(BufferKind::Index, &destroyed);
        FakeBuffer *second = new FakeBuffer(BufferKind::Index, &destroyed);

        const BufferHandle h1 = Register(map, first);
        const BufferHandle h2 = Register(map, second);

        Check(h1.IsValid() && h2.IsValid(), "BO-2 两条 IBO 都必须登记成功");
        Check(!(h1 == h2), "BO-2 不同载荷必须拿到不同身份");
        Check(map.GetStats().live_count == 2u, "BO-2 存活计数必须等于已登记条数");
        Check(map.GetStats().registration_committed == 2u, "BO-2 提交计数必须如实累加");
        Check(map.GetStats().reserved_count == 0u, "BO-2 提交后不得残留在途预留");

        Check(map.FindHandle(first) == h1, "BO-2 载荷→句柄反查必须往返一致");
        Check(map.FindHandle(second) == h2, "BO-2 第二条载荷反查必须往返一致");
        Check(map.PeekForDiagnostics(h1) == first, "BO-2 诊断窥探必须解析到原载荷");

        {
            BufferBorrow borrow = BorrowIndexOnly(map, h1);
            Check(bool(borrow) && borrow.Get() == first, "BO-2 带租约借用必须拿到原载荷");
            Check(borrow.GetHandle() == h1, "BO-2 借用必须携带原身份");
            Check(map.GetStats().borrowed_count == 1u, "BO-2 借用计数必须如实累加");
        }

        Check(map.GetStats().borrowed_count == 0u, "BO-2 借用析构必须自动归还租约");

        BufferOwner *handed_over = nullptr;
        Check(map.ReleaseSlot(h1, handed_over) == BufferSlotMap::ReleaseResult::Released, "BO-2 无借用时必须立即交出载荷");
        Check(handed_over == first, "BO-2 交出的必须正是登记的载荷");
        BufferLifecycleAccess::Destroy(handed_over);

        handed_over = nullptr;
        Check(map.ReleaseSlot(h2, handed_over) == BufferSlotMap::ReleaseResult::Released, "BO-2 第二条必须同样可释放");
        BufferLifecycleAccess::Destroy(handed_over);

        Check(destroyed == 2, "BO-2 每条载荷必须恰好销毁一次");
        Check(map.GetStats().live_count == 0u, "BO-2 全部释放后不得有存活槽");
    }

    // ── 3. 失败不留半登记 ─────────────────────────────────────────────────
    void TestFailureLeavesNoHalfRegistration()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 11), "BO-3 域登记必须成功");

        // 3a. 空载荷：预留必须被拒，且不得占用任何身份。
        const BufferSlotMap::RegistrationReservation null_reservation = map.ReserveRegistration(nullptr);
        Check(!null_reservation.valid, "BO-3 空载荷的登记预留必须被拒");
        Check(map.GetStats().live_count == 0u && map.GetStats().reserved_count == 0u,
              "BO-3 被拒的预留不得留下任何计数");

        // 3b. 容量预留失败（故障注入）：创建入口必须在动用 GPU 之前就失败。
        map.SetFaultInjectionForTesting(false, true, false);
        Check(!map.ReserveSlotCapacityForRegistration(), "BO-3 注入故障后容量预留必须失败");

        int destroyed = 0;
        FakeBuffer *payload = new FakeBuffer(BufferKind::Index, &destroyed);
        Check(!Register(map, payload).IsValid(), "BO-3 容量预留失败时登记必须整体失败");
        Check(map.GetStats().live_count == 0u && map.GetStats().reserved_count == 0u,
              "BO-3 登记失败不得留下半登记");
        BufferLifecycleAccess::Destroy(payload);     // 生产路径在此处就地销毁已创建的 GPU 缓冲
        Check(destroyed == 1, "BO-3 失败回滚必须恰好销毁一次");
        map.SetFaultInjectionForTesting(false, false, false);

        // 3c. 预留成功但取消：身份与计数必须一字未动地回到原样。
        payload = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferSlotMap::RegistrationReservation reservation = map.ReserveRegistration(payload);
        Check(reservation.valid, "BO-3 正常预留必须成功");
        Check(map.GetStats().reserved_count == 1u, "BO-3 预留必须如实计入在途数");
        Check(!map.IsAlive(map.ReservationIdentity(reservation)), "BO-3 在途登记对外不得可解析");

        map.CancelRegistration(reservation);
        Check(map.GetStats().reserved_count == 0u, "BO-3 取消后在途数必须归零");
        Check(map.GetStats().live_count == 0u, "BO-3 取消后不得有存活槽");
        BufferLifecycleAccess::Destroy(payload);
        Check(destroyed == 2, "BO-3 取消路径必须把载荷所有权交回调用方");

        // 3d. 容量上限：超出后必须失败而不是悄悄扩容。
        //     上限只能在「从未发过身份」的新表上设置，因此另起一张表。
        BufferSlotMap capped;
        Check(BindDeviceDomain(capped, 41), "BO-3 新表域登记必须成功");
        Check(capped.SetSlotCapacityForTesting(1), "BO-3 测试容量上限必须可设置");

        FakeBuffer *only = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle accepted = Register(capped, only);
        Check(accepted.IsValid(), "BO-3 容量内的第一条必须成功");

        FakeBuffer *overflow = new FakeBuffer(BufferKind::Index, &destroyed);
        Check(!Register(capped, overflow).IsValid(), "BO-3 超出容量必须失败");
        Check(capped.GetStats().live_count == 1u, "BO-3 失败不得改变存活计数");
        BufferLifecycleAccess::Destroy(overflow);

        BufferOwner *handed_over = nullptr;
        Check(capped.ReleaseSlot(accepted, handed_over) == BufferSlotMap::ReleaseResult::Released,
              "BO-3 容量内那条必须可释放");
        BufferLifecycleAccess::Destroy(handed_over);
        Check(destroyed == 4, "BO-3 全部路径合计销毁次数必须精确");
    }

    // ── 4. 借用未归还 ⇒ 准入关闭必须被拒 ─────────────────────────────────
    void TestBorrowBlocksAdmittedClose()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 13), "BO-4 域登记必须成功");

        int destroyed = 0;
        FakeBuffer *payload = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle handle = Register(map, payload);
        Check(handle.IsValid(), "BO-4 登记必须成功");

        {
            BufferBorrow borrow = BorrowIndexOnly(map, handle);
            Check(bool(borrow), "BO-4 借用必须成功");

            const BufferSlotMap::CloseBlockers peek = map.PeekCloseBlockers();
            Check(peek.borrow_slots == 1u, "BO-4 只读普查必须看到未归还的借用");
            Check(!map.ClosedViaAdmission(), "BO-4 只读普查不得关闭域");

            BufferSlotMap::CloseBlockers blockers;
            Check(map.TryClose(nullptr, &blockers) == BufferSlotMap::CloseResult::BlockedByUses,
                  "BO-4 有借用未归还时必须拒绝准入关闭");
            Check(blockers.borrow_slots == 1u, "BO-4 拒绝必须归因到具体借用数");
            Check(!map.ClosedViaAdmission(), "BO-4 被拒的域不得记为已准入关闭");
            Check(destroyed == 0, "BO-4 被拒时不得销毁任何载荷");
        }

        BufferSlotMap::CloseBlockers blockers;
        Check(map.TryClose(nullptr, &blockers) == BufferSlotMap::CloseResult::Closed,
              "BO-4 借用归还后必须准入关闭成功");
        Check(map.ClosedViaAdmission(), "BO-4 成功路径必须记为准入关闭（而非析构兜底）");

        // 域已关闭：身份失效，但载荷所有权仍在所有者手里，必须仍能交出并销毁。
        BufferOwner *handed_over = nullptr;
        const BufferSlotMap::ReleaseResult result = map.ReleaseSlot(handle, handed_over);
        Check(result == BufferSlotMap::ReleaseResult::Failed && handed_over == nullptr,
              "BO-4 关域后旧句柄不得再释放（身份已失效）");

        ValueArray<BufferOwner *> alive;
        map.TakeAllAlive(alive);
        Check(alive.GetCount() == 0, "BO-4 关域已让全部槽位失效，不再有存活载荷可取");

        BufferLifecycleAccess::Destroy(payload);     // 关域后的兜底回收由所有者负责；本例直接交出所有权
        Check(destroyed == 1, "BO-4 载荷最终必须恰好销毁一次");
    }

    // ── 5. DeferredUses：借用未归还时释放不销毁，归还后恰好交出一次 ────────
    void TestDeferredUsesThenDrain()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 17), "BO-5 域登记必须成功");

        int destroyed = 0;
        FakeBuffer *payload = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle handle = Register(map, payload);
        Check(handle.IsValid(), "BO-5 登记必须成功");

        BufferBorrow borrow = BorrowIndexOnly(map, handle);
        Check(bool(borrow), "BO-5 借用必须成功");

        BufferOwner *handed_over = nullptr;
        Check(map.ReleaseSlot(handle, handed_over) == BufferSlotMap::ReleaseResult::DeferredUses,
              "BO-5 仍有借用时必须返回 DeferredUses 而不是立即交出");
        Check(handed_over == nullptr, "BO-5 推迟释放不得交出载荷");
        Check(destroyed == 0, "BO-5 推迟释放期间载荷必须仍存活");
        Check(!map.IsAlive(handle), "BO-5 推迟释放后身份必须已失效（不得再被借出）");
        Check(borrow.Get() == payload, "BO-5 已持有的借用仍可安全使用载荷");

        ValueArray<BufferOwner *> drained;
        map.TakePendingReleased(drained);
        Check(drained.GetCount() == 0, "BO-5 借用未归还时不得有可回收载荷");

        borrow.Reset();

        map.TakePendingReleased(drained);
        Check(drained.GetCount() == 1, "BO-5 最后一次归还必须把载荷交进待回收队列");
        Check(drained[0] == payload, "BO-5 交出的必须正是原载荷");

        for (int i = 0; i < drained.GetCount(); ++i)
            BufferLifecycleAccess::Destroy(drained[i]);
        Check(destroyed == 1, "BO-5 载荷必须恰好销毁一次");

        drained.Clear();
        map.TakePendingReleased(drained);
        Check(drained.GetCount() == 0, "BO-5 回收队列必须只交出一次（不得重复销毁）");

        BufferSlotMap::CloseBlockers blockers;
        Check(map.TryClose(nullptr, &blockers) == BufferSlotMap::CloseResult::Closed,
              "BO-5 借用归还且载荷回收后必须准入关闭成功");
    }

    // ── 6. 失效句柄：释放后旧身份必须全线拒绝 ─────────────────────────────
    void TestStaleHandleRejected()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 19), "BO-6 域登记必须成功");

        int destroyed = 0;
        FakeBuffer *payload = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle stale = Register(map, payload);
        Check(stale.IsValid(), "BO-6 登记必须成功");

        BufferOwner *handed_over = nullptr;
        Check(map.ReleaseSlot(stale, handed_over) == BufferSlotMap::ReleaseResult::Released, "BO-6 首次释放必须成功");
        BufferLifecycleAccess::Destroy(handed_over);
        Check(destroyed == 1, "BO-6 首次释放必须恰好销毁一次");

        Check(!map.IsAlive(stale), "BO-6 释放后旧身份必须失效");
        Check(map.PeekForDiagnostics(stale) == nullptr, "BO-6 旧身份不得再解析出悬空指针");

        BorrowStatus status = BorrowStatus::Ok;
        BufferBorrow borrow = BufferBorrow::TryBorrow(map, stale, &status);
        Check(!borrow, "BO-6 旧身份不得再借出");
        Check(status != BorrowStatus::Ok, "BO-6 借用失败必须带可归因的原因");

        handed_over = nullptr;
        Check(map.ReleaseSlot(stale, handed_over) == BufferSlotMap::ReleaseResult::Failed,
              "BO-6 重复释放必须返回 Failed（什么都没变）");
        Check(handed_over == nullptr, "BO-6 重复释放不得交出载荷");
        Check(destroyed == 1, "BO-6 重复释放不得二次销毁");

        // 槽位复用后旧身份仍必须失效（代际防 ABA）。
        FakeBuffer *reused = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle fresh = Register(map, reused);
        Check(fresh.IsValid(), "BO-6 槽位复用必须成功");
        Check(!(fresh == stale), "BO-6 复用槽位必须换发新代际");
        Check(map.PeekForDiagnostics(stale) == nullptr, "BO-6 复用后旧身份仍不得解析");

        handed_over = nullptr;
        Check(map.ReleaseSlot(fresh, handed_over) == BufferSlotMap::ReleaseResult::Released, "BO-6 新身份必须可释放");
        BufferLifecycleAccess::Destroy(handed_over);
        Check(destroyed == 2, "BO-6 两条载荷合计恰好销毁两次");
    }

    // ── 7. 错子类：句柄有效但载荷不是 IBO ⇒ 必须拒绝 ──────────────────────
    void TestWrongKindRejected()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 23), "BO-7 域登记必须成功");

        int destroyed = 0;
        FakeBuffer *vab = new FakeBuffer(BufferKind::VertexAttrib, &destroyed);
        const BufferHandle vab_handle = Register(map, vab);
        Check(vab_handle.IsValid(), "BO-7 同一张表必须能登记非 IBO 子类");
        Check(map.IsAlive(vab_handle), "BO-7 非 IBO 身份本身是有效的");

        {
            BufferBorrow wrong = BorrowIndexOnly(map, vab_handle);
            Check(!wrong, "BO-7 按 IBO 借用 VertexAttribBuffer 必须被拒（否则就是类型混淆）");
        }

        Check(map.GetStats().borrowed_count == 0u, "BO-7 被拒的借用不得留下租约");

        FakeBuffer *ibo = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle ibo_handle = Register(map, ibo);
        {
            BufferBorrow right = BorrowIndexOnly(map, ibo_handle);
            Check(bool(right) && right.Get() == ibo, "BO-7 真正的 IBO 必须仍可借用");
        }

        BufferOwner *handed_over = nullptr;
        Check(map.ReleaseSlot(ibo_handle, handed_over) == BufferSlotMap::ReleaseResult::Released, "BO-7 IBO 必须可释放");
        BufferLifecycleAccess::Destroy(handed_over);
        Check(map.ReleaseSlot(vab_handle, handed_over) == BufferSlotMap::ReleaseResult::Released, "BO-7 VertexAttribBuffer 必须可释放");
        BufferLifecycleAccess::Destroy(handed_over);
        Check(destroyed == 2, "BO-7 两条载荷必须各销毁一次");
    }

    // ── 8. 设备换代：旧表不得被复用 ───────────────────────────────────────
    void TestDeviceGenerationInvalidates()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 29), "BO-8 域登记必须成功");

        int destroyed = 0;
        FakeBuffer *payload = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle handle = Register(map, payload);
        Check(handle.IsValid(), "BO-8 登记必须成功");

        map.AdvanceDeviceGeneration();

        Check(!map.IsAlive(handle), "BO-8 换代后旧身份必须失效");
        Check(map.PeekForDiagnostics(handle) == nullptr, "BO-8 换代后不得解析出旧载荷");

        FakeBuffer *after = new FakeBuffer(BufferKind::Index, &destroyed);
        Check(!Register(map, after).IsValid(), "BO-8 换代后的旧表不得再接受登记");
        BufferLifecycleAccess::Destroy(after);

        Check(map.GetStats().live_count == 0u, "BO-8 换代必须让全部旧槽位失效");
        BufferLifecycleAccess::Destroy(payload);
        Check(destroyed == 2, "BO-8 载荷销毁次数必须精确");
    }

    // ── 9. 共享 IBO：多个观察者、一个所有者，只销毁一次 ────────────────────
    void TestSharedIboDestroyedExactlyOnce()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 31), "BO-9 域登记必须成功");

        int destroyed = 0;
        FakeBuffer *shared = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle owner_handle = Register(map, shared);
        Check(owner_handle.IsValid(), "BO-9 共享 IBO 必须登记成功");

        // 所有者（GeometryBufferPool）持带租约借用；两个几何体只持非拥有观察指针。
        BufferBorrow owner_borrow(map, owner_handle);
        Check(bool(owner_borrow), "BO-9 所有者借用必须成功");

        BufferOwner *observer_a = owner_borrow.Get();
        BufferOwner *observer_b = owner_borrow.Get();
        Check(observer_a == observer_b, "BO-9 两个观察者必须指向同一条共享 IBO");

        // 缺陷复现口径：改造前 `GeometryData::InitIBO` 无条件 delete，
        // 第二个几何体会把共享 IBO 删掉。现在观察者只能置空自己的指针。
        observer_a = nullptr;
        Check(destroyed == 0, "BO-9 观察者解绑不得销毁共享载荷");
        observer_b = nullptr;
        Check(destroyed == 0, "BO-9 第二个观察者解绑同样不得销毁");

        // 所有者按「先归还借用、再释放身份」的次序回收。
        owner_borrow.Reset();
        BufferOwner *handed_over = nullptr;
        Check(map.ReleaseSlot(owner_handle, handed_over) == BufferSlotMap::ReleaseResult::Released,
              "BO-9 借用归还后必须立即交出载荷");
        Check(handed_over == shared, "BO-9 交出的必须是共享载荷本身");
        BufferLifecycleAccess::Destroy(handed_over);
        Check(destroyed == 1, "BO-9 共享 IBO 必须恰好销毁一次");

        handed_over = nullptr;
        Check(map.ReleaseSlot(owner_handle, handed_over) == BufferSlotMap::ReleaseResult::Failed,
              "BO-9 重复释放必须失败而不是二次销毁");
        Check(destroyed == 1, "BO-9 重复释放后销毁次数必须仍为 1");
    }

    // ── 10. 次序纪律：先释放后归还 ⇒ 只能拿到 DeferredUses ─────────────────
    void TestReleaseBeforeReturnIsDeferred()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 37), "BO-10 域登记必须成功");

        int destroyed = 0;
        FakeBuffer *payload = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle handle = Register(map, payload);
        BufferBorrow borrow(map, handle);
        Check(bool(borrow), "BO-10 借用必须成功");

        BufferOwner *handed_over = nullptr;
        Check(map.ReleaseSlot(handle, handed_over) == BufferSlotMap::ReleaseResult::DeferredUses,
              "BO-10 借用未归还就释放必须推迟（这正是生产里必须先 Reset 借用的原因）");
        Check(destroyed == 0, "BO-10 推迟期间不得销毁");

        // 在途回收任务必须挡住准入关闭，直到借用归还。
        BufferSlotMap::CloseBlockers blockers;
        Check(map.TryClose(nullptr, &blockers) == BufferSlotMap::CloseResult::BlockedByUses,
              "BO-10 在途回收任务必须挡住准入关闭");

        borrow.Reset();
        ValueArray<BufferOwner *> drained;
        map.TakePendingReleased(drained);
        Check(drained.GetCount() == 1, "BO-10 归还后必须交出载荷");
        for (int i = 0; i < drained.GetCount(); ++i)
            BufferLifecycleAccess::Destroy(drained[i]);
        Check(destroyed == 1, "BO-10 载荷必须恰好销毁一次");

        Check(map.TryClose(nullptr, &blockers) == BufferSlotMap::CloseResult::Closed,
              "BO-10 收敛后必须准入关闭成功");
        Check(map.ClosedViaAdmission(), "BO-10 必须记为准入关闭");
    }

    // ── BO-11：IBO 的 transfer 能力位（rhp-buffer-transfer-cap）─────────────
    //
    // 为什么这一步必须存在：句柄所有权只证明「谁负责销毁」，不证明「命令能读写它」。
    // 试点后续要拿真实 copy 命令做判据，而 IBO 此前四条 policy 全都不带 TRANSFER_SRC，
    // 只能当 copy 的目标。能力位缺失在纯 CPU 侧不会报错，只在真机 copy 时才暴露，
    // 所以这里把「唯一掩码 + 三条路径都用它」钉成源码契约。
    // 真机上「IBO 确实能当 copy 源」由 TestBufferTransferCapGPU 判定。

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    int CountOccurrences(const AnsiString &src, const char *needle)
    {
        const int   len = static_cast<int>(strlen(needle));
        const char *p   = src.c_str();
        int         n   = 0;

        while (p && (p = strstr(p, needle)) != nullptr)
        {
            ++n;
            p += len;
        }
        return n;
    }

    // 段落内计数；定位失败返回 -1（fail-closed，绝不把「找不到」当成 0 次）。
    int CountInSegment(const AnsiString &src, const char *begin_needle,
                       const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return -1;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return -1;

        return CountOccurrences(AnsiString(begin, static_cast<int>(end - begin)), needle);
    }

    // 编译期就钉住：掩码是常量表达式，且双向 transfer 齐全。
    static_assert(IndexBufferUsage().Has(BufferUsageFlagBits::eTransferSrc),
                  "IBO 必须能作 copy 源");
    static_assert(IndexBufferUsage().Has(BufferUsageFlagBits::eTransferDst),
                  "IBO 必须能作 copy 目标");

    void TestTransferCapabilityContract()
    {
        constexpr BufferUsageFlags u = IndexBufferUsage();

        Check(u.Has(BufferUsageFlagBits::eIndexBuffer), "BO-11 索引绘制能力位不得丢");
        Check(u.Has(BufferUsageFlagBits::eStorageBuffer), "BO-11 SSBO 查表能力位不得丢");
        Check(u.Has(BufferUsageFlagBits::eShaderDeviceAddress), "BO-11 BDA 能力位不得丢");
        Check(u.Has(BufferUsageFlagBits::eTransferDst), "BO-11 必须可被 DMA 写入");
        Check(u.Has(BufferUsageFlagBits::eTransferSrc), "BO-11 必须可作真实 copy 命令的源");
        Check(!u.HasAny(BufferUsageFlagBits::eVertexBuffer | BufferUsageFlagBits::eUniformBuffer),
              "BO-11 范围仅 IBO：不得顺手带上 VertexAttribBuffer/UBO 能力位");

        AnsiString ibo_src, ibo_hdr, staged_src;

        if (!ReadSource(OS_TEXT("src/Render/Vulkan/buffer/IndexBuffer.cpp"), ibo_src)
            || !ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/IndexBuffer.h"), ibo_hdr)
            || !ReadSource(OS_TEXT("src/Render/Vulkan/buffer/StagedBufferFactory.cpp"), staged_src))
        {
            Check(false, "BO-11 三个源文件必须可读（从仓库根运行本测试）");
            return;
        }

        Check(SegmentContains(ibo_src, "if(policy==BufferAllocPolicy::GPUDeviceLocal)",
                              "if(policy==BufferAllocPolicy::StagedUpload", "IndexBufferUsage()"),
              "BO-11 GPUDeviceLocal 路径必须用统一掩码");
        Check(SegmentContains(ibo_src, "if(policy==BufferAllocPolicy::StagedUpload",
                              "MemoryUsage mem_usage=MemoryUsage::CPUOnly;", "IndexBufferUsage()"),
              "BO-11 StagedUpload/GPUOnly 路径必须用统一掩码");
        Check(SegmentContains(ibo_src, "MemoryUsage mem_usage=MemoryUsage::CPUOnly;",
                              "}//namespace hgl::render::vulkan", "IndexBufferUsage()"),
              "BO-11 ReBar/Readback 路径必须用统一掩码");

        Check(!strstr(ibo_src.c_str(), "VK_BUFFER_USAGE_INDEX_BUFFER_BIT |"),
              "BO-11 不得残留各路径手写的 INDEX 掩码（漂移就是能力位缺失的来源）");
        Check(CountOccurrences(ibo_src, "IndexBufferUsage()") == 4,
              "BO-11 三条创建路径 + staged 侧 usage 记录，共 4 处引用");
        Check(SegmentContains(ibo_src, "if(policy==BufferAllocPolicy::StagedUpload",
                              "MemoryUsage mem_usage=MemoryUsage::CPUOnly;",
                              "buf.usage=IndexBufferUsage();"),
              "BO-11 手工组装的 DeviceBufferData 必须填准 usage，否则 GetUsage() 报 0");

        Check(strstr(staged_src.c_str(), "usage | BufferUsageFlagBits::eTransferDst") != nullptr,
              "BO-11 CreateStagedBuffer 仍会或上 TRANSFER_DST（与统一掩码幂等）");
        Check(strstr(ibo_hdr.c_str(), "BufferUsageFlags  GetUsage") != nullptr,
              "BO-11 IndexBuffer 必须暴露实际 usage 供核对");
    }

    /**
     * BO-12：rhp-buffer-uses 的生产接线契约（无设备台架）。
     *
     * 真机行为由 TestBufferUploadUsesGPU 证明；这里钉住「接线本身不许漂移」：
     * 用途登记、三态交接、未提交 discard、凭据式完成、不可判定保守保活。
     * 任何一条被改回旧写法（裸 Submit / 水位判完成 / 失败即销毁 staging），
     * 真机用例未必每次都命中，但这里必然失败。
     */
    void TestBufferUploadEvidenceContract()
    {
        AnsiString owner_hdr, upload_src, upload_hdr, task_hdr, owner_src;

        if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/BufferOwner.h"), owner_hdr)
            || !ReadSource(OS_TEXT("src/Scene/module/GpuUploadQueue.cpp"), upload_src)
            || !ReadSource(OS_TEXT("inc/hgl/scene/module/GpuUploadQueue.h"), upload_hdr)
            || !ReadSource(OS_TEXT("inc/hgl/scene/module/GpuUploadTask.h"), task_hdr)
            || !ReadSource(OS_TEXT("src/Render/Vulkan/buffer/BufferOwner.cpp"), owner_src))
        {
            Check(false, "BO-12 五个源文件必须可读（从仓库根运行本测试）");
            return;
        }

        // ── 资源身份：唯一权威是本体注册表（设备工厂创建的缓冲同样有身份）──
        Check(strstr(owner_hdr.c_str(), "return MakeResourceIdentity(object_handle_);") != nullptr,
              "BO-12 BufferOwner 的资源身份必须只来自本体登记句柄");
        Check(!SegmentContains(owner_hdr, "ResourceIdentity  GetResourceIdentity() const",
                              "};//class BufferOwner", "owner_id_"),
              "BO-12 资源身份函数不得再引用对象计数器（计数器只服务存活令牌诊断）");
        Check(strstr(owner_hdr.c_str(), "key.generation = handle_.Generation();") == nullptr,
              "BO-12 不得再用「计数器 + 代际」拼出双字段键");

        // ── 任务侧证据字段 ──
        Check(strstr(task_hdr.c_str(), "submission_token;") != nullptr
              && strstr(task_hdr.c_str(), "GpuSubmissionToken") != nullptr,
              "BO-12 任务必须携带真实提交凭据");
        Check(strstr(task_hdr.c_str(), "submit_unknown") != nullptr
              && strstr(task_hdr.c_str(), "unknown_notified") != nullptr,
              "BO-12 任务必须能表达「结果不可判定」且终态只通知一次");

        const char *dispatch_begin = "GpuUploadQueue::DispatchBufferToBuffer(GpuUploadTask *task)";
        const char *dispatch_end   = "bool GpuUploadQueue::ReportBufferTaskCompletion(GpuUploadTask *task)";
        Check(strstr(upload_src.c_str(), dispatch_begin) != nullptr
              && strstr(upload_src.c_str(), dispatch_end) != nullptr,
              "BO-12 缓冲派发与完成回报两个函数必须都在");

        // ── 用途登记：源 Read + 目标 Write，且目标把源纳入依赖闭包 ──
        Check(SegmentContains(upload_src, dispatch_begin, dispatch_end,
                              "task->src_key = task->staging_buffer->GetResourceIdentity();"),
              "BO-12 源身份必须取自真实 staging 缓冲");
        Check(SegmentContains(upload_src, dispatch_begin, dispatch_end,
                              "task->dst_key = task->target_buffer->GetResourceIdentity();"),
              "BO-12 目标身份必须取自真实目标缓冲");
        Check(SegmentContains(upload_src, dispatch_begin, dispatch_end,
                              "RecordResourceUse(task->src_key, ::hgl::render::vulkan::ResourceUsage::Read, task->src_lease)"),
              "BO-12 源必须登记为 Read");
        Check(SegmentContains(upload_src, dispatch_begin, dispatch_end,
                              "task->dst_key, ::hgl::render::vulkan::ResourceUsage::Write, copy_deps, 1u, task->dst_lease"),
              "BO-12 目标必须登记为 Write 且带上源依赖");

        // ── Begin 成功 ≠ 可登记：必须显式核对 Recording ──
        Check(SegmentContains(upload_src, dispatch_begin, dispatch_end,
                              "GetState() != ::hgl::render::vulkan::ResourceUseSetState::Recording"),
              "BO-12 必须显式核对用途集合处于 Recording");
        Check(SegmentContains(upload_src, dispatch_begin, dispatch_end, "IsFrozen()"),
              "BO-12 已隔离的命令单元必须终态失败，不得静默无限重试");

        // ── 三态交接：不许退回布尔 Submit ──
        Check(SegmentContains(upload_src, dispatch_begin, dispatch_end,
                              "queue->SubmitDetailed(cmd_buf, nullptr, 0, &buffer_signal, 1)"),
              "BO-12 缓冲支路必须走三态 SubmitDetailed");
        Check(!SegmentContains(upload_src, dispatch_begin, dispatch_end, "queue->Submit("),
              "BO-12 不得残留把三态压成布尔的旧 Submit");
        Check(SegmentContains(upload_src, dispatch_begin, dispatch_end, "submit_result.IsSubmitted()"),
              "BO-12 必须区分「已提交」");
        Check(SegmentContains(upload_src, dispatch_begin, dispatch_end,
                              "submit_result.IsDeterministicNotSubmitted()"),
              "BO-12 必须区分「确定未提交」与「可能已发出」");

        // ── 未提交 ⇒ discard 协议；lane 信号绝不落地 ──
        Check(SegmentContains(upload_src, "submit_result.IsDeterministicNotSubmitted()",
                              "task->submit_unknown = true;", "ConfirmUseDiscard(submit_result.reason)"),
              "BO-12 确定未提交必须由所有者确认丢弃");
        Check(!SegmentContains(upload_src, "submit_result.IsDeterministicNotSubmitted()",
                               "task->submit_unknown = true;", "CommitSignalValue"),
              "BO-12 未提交分支不得提交 lane 信号值");
        Check(SegmentContains(upload_src, "buffer-copy-end-failed", "const uint64_t lane_signal",
                              "task->uses_recorded = false;"),
              "BO-12 收口失败必须清除用途登记标记");
        Check(SegmentContains(upload_src, "buffer-copy-end-failed", "const uint64_t lane_signal",
                              "ConfirmUseDiscard(\"buffer-copy-end-failed\")"),
              "BO-12 录制收口失败也必须丢弃已登记用途");

        // ── 不可判定 ⇒ 保守保活，绝不提前销毁 staging ──
        Check(!SegmentContains(upload_src, "task->submit_unknown = true;",
                               "return DispatchOutcome::Submitted;", "BufferLifecycleAccess::Destroy(task->staging_buffer)"),
              "BO-12 不可判定分支不得销毁 staging");
        Check(SegmentContains(upload_src, "task->submit_unknown = true;",
                              "return DispatchOutcome::Submitted;", "task_scheduler.MarkInFlight(task)"),
              "BO-12 不可判定任务必须留在在飞表");

        // ── 完成判据只认真实凭据，且三条同步路径都要回报 ──
        Check(strstr(upload_hdr.c_str(), "bool ReportBufferTaskCompletion(GpuUploadTask *task);") != nullptr,
              "BO-12 完成回报必须是队列的正式成员，并能报告是否真的回报成功");
        Check(strstr(upload_hdr.c_str(), "bool SettleTask(GpuUploadTask *task);") != nullptr,
              "BO-12 三条同步路径必须共用唯一终态结算入口");
        Check(CountOccurrences(upload_src, "if (SettleTask(task))") == 1
                  && CountOccurrences(upload_src, "if (done && SettleTask(task))") == 1
                  && CountOccurrences(upload_src, "WaitTask(task_id);") == 1,
              "BO-12 Update / WaitTask 共用统一结算，Immediate 经 WaitTask 进入同一结算");
        Check(CountOccurrences(upload_src, "ReportBufferTaskCompletion(task);") == 1,
              "BO-12 完成回报必须只收口在统一结算入口（不得各路径各写一份）");
        Check(SegmentContains(upload_src, "bool GpuUploadQueue::SettleTask(",
                              "bool GpuUploadQueue::ReportBufferTaskCompletion(",
                              "if (!ReportBufferTaskCompletion(task))"),
              "BO-12 结算入口必须先拿到完成证据，未闭合不得退预算或发终态");
        Check(SegmentContains(upload_src, "bool GpuUploadQueue::SettleTask(",
                              "bool GpuUploadQueue::ReportBufferTaskCompletion(",
                              "if (task->settled)"),
              "BO-12 结算入口必须幂等：同一任务不得重复退预算或重复回调");
        Check(SegmentContains(upload_src, dispatch_end, "void GpuUploadQueue::Update()",
                              "IsSubmissionComplete(task->submission_token)"),
              "BO-12 完成判定必须按本次提交的凭据，而不是队列水位");
        Check(SegmentContains(upload_src, dispatch_end, "void GpuUploadQueue::Update()",
                              "DependencyCompletion::Complete"),
              "BO-12 只有证明完成才回报 Complete");
        Check(SegmentContains(upload_src, "void GpuUploadQueue::Update()",
                              "// 2. 按优先级由高到低调度就绪任务", "done = task->completion_reported;"),
              "BO-12 缓冲支路不得沿用水位判完成");
        Check(SegmentContains(upload_src, "void GpuUploadQueue::Update()",
                              "// 2. 按优先级由高到低调度就绪任务", "if (task->submit_unknown)"),
              "BO-12 Update 必须单独收敛不可判定任务");
        const char *unknown_defer =
            "驱动可能已发出但结果不可判定：既不能按水位猜完成";

        Check(SegmentContains(upload_src, unknown_defer, "continue;", "终态推迟到"),
              "BO-12 不可判定分支必须明确把终态推迟到设备空闲证明之后");
        Check(!SegmentContains(upload_src, unknown_defer, "continue;", "ReleaseStagingBytes"),
              "BO-12 不可判定任务在 Update 里不得退还 staging 预算（那等于宣称可再分配）");
        Check(!SegmentContains(upload_src, unknown_defer, "continue;", "task->on_complete"),
              "BO-12 不可判定任务不得在 Update 里提前发终态（否则 owner 会提前回收）");

        // ── 终态必须等到设备级完成证明（WaitIdle）之后 ──
        Check(strstr(upload_hdr.c_str(), "QuiesceOutcome Quiesce();") != nullptr,
              "BO-12 队列必须提供可区分结论的设备空闲收敛入口");
        Check(SegmentContains(upload_src, "GpuUploadQueue::QuiesceOutcome GpuUploadQueue::QuiesceOwner(",
                              "// 回调在锁外执行", "WaitIdleResult()"),
              "BO-12 Quiesce 必须先证明设备空闲");
        Check(SegmentContains(upload_src, "GpuUploadQueue::QuiesceOutcome GpuUploadQueue::QuiesceOwner(",
                              "// 回调在锁外执行", "VK_ERROR_DEVICE_LOST"),
              "BO-12 Quiesce 必须区分设备丢失与无法证明");
        Check(SegmentContains(upload_src, "GpuUploadQueue::QuiesceOutcome GpuUploadQueue::QuiesceOwner(",
                              "return wait == VK_ERROR_DEVICE_LOST", "notify[i]->on_complete"),
              "BO-12 Quiesce 必须在完成证明之后才发终态");
        Check(SegmentContains(upload_src, "GpuUploadQueue::QuiesceOutcome GpuUploadQueue::QuiesceOwner(",
                              "notify.Add(task);",
                              "Quiesce could not reserve notification snapshot"),
              "BO-12 通知快照必须在任何状态变更之前预留完毕");
        Check(SegmentContains(upload_src, "GpuUploadQueue::QuiesceOutcome GpuUploadQueue::QuiesceOwner(",
                              "notify.Add(task);", "task->owner_tag != owner_tag"),
              "BO-12 单 owner 关闭只能结算自己的任务");

        // ── 无试点专用假 token / 无第二套提交器 ──
        Check(!SegmentContains(upload_src, dispatch_begin, dispatch_end, "GetSubmitCount()"),
              "BO-12 不得在提交返回后重新组装凭据");
        Check(!SegmentContains(upload_src, dispatch_begin, dispatch_end, "GpuSubmissionToken{"),
              "BO-12 不得手工伪造提交凭据");

        // ── 终态回调必须真的落到任务上（否则成功证据永远交不出去）──
        const char *enqueue_regions_begin =
            "GpuUploadQueue::EnqueueBufferCopyRegions(::hgl::render::vulkan::Buffer *staging, ::hgl::render::vulkan::BufferOwner *target,";
        const char *enqueue_copy_begin =
            "uint64_t GpuUploadQueue::EnqueueBufferCopy(::hgl::render::vulkan::Buffer *staging, VkDeviceSize src_offset,";
        Check(SegmentContains(upload_src, enqueue_regions_begin, enqueue_copy_begin,
                              "task->on_complete"),
              "BO-12 缓冲入队必须把完成回调赋给任务");
        Check(SegmentContains(upload_src, enqueue_regions_begin, enqueue_copy_begin,
                              "task->user_data"),
              "BO-12 缓冲入队必须把回调上下文赋给任务");
        Check(SegmentContains(upload_src, enqueue_copy_begin, dispatch_begin,
                              "on_complete, user_data"),
              "BO-12 单区间便捷入口必须把回调透传给多区间入口");

        // ── 纯 device-local 缓冲销毁前必须注销对象台账（否则报假泄漏）──
        const char *owner_dtor_begin = "BufferOwner::~BufferOwner()";
        const char *owner_dtor_end   = "}//namespace hgl::render::vulkan";
        Check(SegmentContains(owner_src, owner_dtor_begin, owner_dtor_end,
                              "UntrackObject(VK_OBJECT_TYPE_BUFFER"),
              "BO-12 BufferOwner 析构必须注销 BUFFER 台账");
        Check(SegmentContains(owner_src, owner_dtor_begin,
                              "if(buf.buffer) vkDestroyBuffer(device, buf.buffer, nullptr);",
                              "UntrackObject(VK_OBJECT_TYPE_BUFFER"),
              "BO-12 注销必须发生在 vkDestroyBuffer 之前");
    }

    // ── 13. rhp-buffer-retire：退休时机纪律（静默点 / 凭据 / 两种次序 / 可重试）──
    //
    // 为什么这一步必须存在：句柄表只回答「谁负责销毁」，退休环回答「什么时候
    // 才允许销毁」。生产此前在 `BufferManager::ReleaseIBO` 里就地 delete，等于
    // 把「请求释放」当成「可以销毁」—— GPU 还在读就销毁是 use-after-free。
    // 这里在**生产同一个**环与队列上钉住：未静默一律拒绝且一字未改；静默后
    // 恰好销毁一次；「先退休后归还」与「先归还后退休」两种次序都不提前销毁；
    // Unknown / Pending / 无预言机一律保留；预留失败可重试。
    // 真机上「GPU 确实 Pending 时资源仍存活、解除等待后读回正确」由
    // TestBufferRetireGPU 判定。

    struct StubOracle : public SubmissionCompletionOracle
    {
        SubmissionCompletion verdict = SubmissionCompletion::Unknown;

        SubmissionCompletion Query(const GpuSubmissionToken &) const override { return verdict; }
    };

    GpuSubmissionToken MakeToken(const uint64 serial)
    {
        GpuSubmissionToken t;
        t.queue_instance    = 0x5151u;
        t.device_generation = 7u;
        t.submit_serial     = serial;
        t.fence_index       = 1u;
        t.submitted         = 1u;
        return t;
    }

    bool OrderedBefore(const AnsiString &src, const char *first, const char *second)
    {
        const char *a = strstr(src.c_str(), first);
        const char *b = strstr(src.c_str(), second);
        return a && b && a < b;
    }

    void TestBufferRetireContract()
    {
        // ── 13a/13b. 未静默拒绝（一字未改）→ 静默后恰好销毁一次 ──
        {
            BufferSlotMap map;
            Check(BindDeviceDomain(map, 7), "BO-13 DeviceBound 域必须登记成功");

            DeferredRetirementQueue queue;
            BufferRetireRing        ring(map, queue, false);

            int         destroyed = 0;
            FakeBuffer *payload   = new FakeBuffer(BufferKind::Index, &destroyed);
            const BufferHandle h  = Register(map, payload);
            Check(h.IsValid(), "BO-13 载荷必须登记成功");

            Check(ring.RetireQuiesced(h, false, "not-quiesced")
                      == BufferRetireRing::RetireResult::RejectedNoToken,
                  "BO-13 未证明静默必须拒绝退休");
            Check(map.IsAlive(h), "BO-13 拒绝后句柄必须仍活");
            Check(map.PeekForDiagnostics(h) == payload, "BO-13 拒绝后载荷必须仍可解析");
            Check(destroyed == 0, "BO-13 拒绝后不得销毁");
            Check(ring.PendingRetirementCount() == 0u && ring.WaitingBorrowCount() == 0u,
                  "BO-13 拒绝不得留下任何记录");

            Check(ring.RetireQuiesced(h, true, "quiesced") == BufferRetireRing::RetireResult::Retired,
                  "BO-13 静默已证明且无借用必须受理并销毁");
            Check(!map.IsAlive(h), "BO-13 受理后身份必须立即失效");
            Check(destroyed == 1, "BO-13 静默销毁必须恰好一次");
            Check(ring.GetStats().destroyed == 1u, "BO-13 销毁计数必须如实累加");
            Check(ring.WaitingBorrowCount() == 0u, "BO-13 已销毁不得残留等待项");

            Check(ring.RetireQuiesced(h, true, "again") == BufferRetireRing::RetireResult::RejectedStale,
                  "BO-13 失效句柄再退休必须拒绝");
            Check(destroyed == 1, "BO-13 二次退休不得再销毁");
        }

        // ── 13c. 次序一：先退休、后归还借用 ⇒ 归还前绝不销毁 ──
        {
            BufferSlotMap map;
            Check(BindDeviceDomain(map, 7), "BO-13 次序一域必须登记成功");

            DeferredRetirementQueue queue;
            BufferRetireRing        ring(map, queue, false);

            int         destroyed = 0;
            FakeBuffer *payload   = new FakeBuffer(BufferKind::Index, &destroyed);
            const BufferHandle h  = Register(map, payload);

            {
                BufferBorrow borrow = BorrowIndexOnly(map, h);
                Check(bool(borrow), "BO-13 次序一借用必须成立");

                Check(ring.RetireQuiesced(h, true, "retire-before-return")
                          == BufferRetireRing::RetireResult::RetiredPendingUses,
                      "BO-13 仍有借用必须推迟而不是销毁");
                Check(!map.IsAlive(h), "BO-13 推迟也必须先失效身份（杜绝新借用）");
                Check(destroyed == 0, "BO-13 借用未归还不得销毁");
                Check(ring.WaitingBorrowCount() == 1u, "BO-13 必须挂一条等待项");

                ring.Pump(nullptr);
                Check(destroyed == 0, "BO-13 借用未归还时泵不得销毁");
                Check(ring.WaitingBorrowCount() == 1u, "BO-13 泵不得丢弃等待项");

                borrow.Reset();
            }

            Check(destroyed == 0, "BO-13 归还本身不销毁（销毁只经环的交付）");
            ring.Pump(nullptr);
            Check(destroyed == 1, "BO-13 归还后泵必须恰好销毁一次");
            Check(ring.WaitingBorrowCount() == 0u, "BO-13 收敛后不得残留等待项");
        }

        // ── 13d. 次序二：先归还借用、后退休 ⇒ 立即恰好销毁一次 ──
        {
            BufferSlotMap map;
            Check(BindDeviceDomain(map, 7), "BO-13 次序二域必须登记成功");

            DeferredRetirementQueue queue;
            BufferRetireRing        ring(map, queue, false);

            int         destroyed = 0;
            FakeBuffer *payload   = new FakeBuffer(BufferKind::Index, &destroyed);
            const BufferHandle h  = Register(map, payload);

            {
                BufferBorrow borrow = BorrowIndexOnly(map, h);
                Check(bool(borrow), "BO-13 次序二借用必须成立");
            }

            Check(destroyed == 0, "BO-13 归还借用不得顺手销毁");
            Check(ring.RetireQuiesced(h, true, "return-before-retire")
                      == BufferRetireRing::RetireResult::Retired,
                  "BO-13 借用已清时退休必须立即销毁");
            Check(destroyed == 1, "BO-13 次序二必须恰好销毁一次");
            Check(ring.WaitingBorrowCount() == 0u, "BO-13 次序二不得残留等待项");
        }

        // ── 13e. 带凭据退休：预留失败可重试；无证明一律保留 ──
        {
            BufferSlotMap map;
            Check(BindDeviceDomain(map, 7), "BO-13 凭据路径域必须登记成功");

            DeferredRetirementQueue queue;
            BufferRetireRing        ring(map, queue, false);

            int         destroyed = 0;
            FakeBuffer *payload   = new FakeBuffer(BufferKind::Index, &destroyed);
            const BufferHandle h  = Register(map, payload);

            queue.SetReserveFailureForTesting(true);
            Check(ring.RetireDetailed(h, MakeToken(1), "reserve-oom")
                      == BufferRetireRing::RetireResult::RejectedQueue,
                  "BO-13 队列预留失败必须拒绝");
            Check(map.IsAlive(h) && destroyed == 0, "BO-13 预留失败后必须一字未改");
            Check(ring.PendingRetirementCount() == 0u, "BO-13 预留失败不得留下记录");
            queue.SetReserveFailureForTesting(false);

            Check(ring.RetireDetailed(h, MakeToken(2), "retry") == BufferRetireRing::RetireResult::Retired,
                  "BO-13 解除失败后重试必须成功");
            Check(!map.IsAlive(h), "BO-13 受理后身份必须失效");
            Check(ring.PendingRetirementCount() == 1u, "BO-13 必须留下一条待完成记录");
            Check(destroyed == 0, "BO-13 受理不等于销毁");

            StubOracle oracle;
            oracle.verdict = SubmissionCompletion::Unknown;
            Check(ring.Pump(&oracle) == 0 && destroyed == 0, "BO-13 Unknown 必须保留（fail-closed）");
            oracle.verdict = SubmissionCompletion::Pending;
            Check(ring.Pump(&oracle) == 0 && destroyed == 0, "BO-13 Pending 必须保留");
            Check(ring.Pump(nullptr) == 0 && destroyed == 0, "BO-13 无预言机必须保留");
            Check(ring.PendingRetirementCount() == 1u, "BO-13 保留期间记录不得丢");

            oracle.verdict = SubmissionCompletion::Complete;
            Check(ring.Pump(&oracle) == 1, "BO-13 证明完成后必须释放一条");
            Check(destroyed == 1, "BO-13 凭据路径必须恰好销毁一次");
            Check(ring.PendingRetirementCount() == 0u, "BO-13 释放后记录必须清空");
            Check(ring.Pump(&oracle) == 0 && destroyed == 1, "BO-13 再泵不得二次销毁");
        }

        // ── 13f. 源码契约：生产路径不得再有就地销毁 / 双排水口 ──
        AnsiString bm_src, bm_hdr, ring_hdr, ctx_src, ctx_hdr, data_src;

        if (!ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src)
            || !ReadSource(OS_TEXT("inc/hgl/scene/module/BufferManager.h"), bm_hdr)
            || !ReadSource(OS_TEXT("inc/hgl/render/vulkan/ResourceRetirementRing.h"), ring_hdr)
            || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_src)
            || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/GraphicsContext.h"), ctx_hdr)
            || !ReadSource(OS_TEXT("src/Scene/geo/VKGeometryData.cpp"), data_src))
        {
            Check(false, "BO-13 必须能读到退休路径源码（请从仓库根运行）");
            return;
        }

        const char *release_begin = "BufferReleaseStatus BufferManager::ReleaseIBO(BufferHandle handle)";
        const char *release_end   = "BufferRetireRing::RetireResult BufferManager::RetireIBO(";
        const char *exec_begin    = "BufferLifecycleExecute BufferManager::ExecuteRetireThunk(";
        const char *exec_end      = "BufferHandle BufferManager::CommitManagedRegistration(";

        Check(CountOccurrences(bm_src, "DrainReleasedIBO") == 0
                  && CountOccurrences(bm_hdr, "DrainReleasedIBO") == 0,
              "BO-13 第二套无凭据排水口必须彻底删除");
        Check(!SegmentContains(bm_src, release_begin, release_end, "delete payload"),
              "BO-13 请求释放不得就地销毁");
        Check(SegmentContains(bm_src, release_begin, release_end, "RequestBufferRetirement("),
              "BO-13 释放入口必须把意图交给唯一生命周期权威（不得各自丢弃）");
        Check(SegmentContains(bm_src, exec_begin, exec_end, "IsQuiesceProven()"),
              "BO-13 免票据释放必须由设备级静默事实把关");
        Check(SegmentContains(bm_src, exec_begin, exec_end, "RetireQuiesced(handle, true"),
              "BO-13 静默释放必须走生产退休环");
        Check(SegmentContains(bm_src, "BufferManager::RequestBufferRetirement(",
                              release_begin, "BufferReleaseStatus::Failed"),
              "BO-13 未受理/未收敛必须回 Failed 或 Accepted，绝不冒充已释放");

        Check(SegmentContains(ring_hdr, "RetireResult RetireQuiesced(", "int Pump(",
                              "if (!quiesce_proven)"),
              "BO-13 环自身也必须 fail-closed 复核静默事实");
        Check(SegmentContains(ring_hdr, "bool DeliverWaiting(", "void AssociateDeferredReleases(",
                              "Ledger::Instance().Destroy(ticket)"),
              "BO-13 静默交付必须经唯一授权销毁点");
        Check(OrderedBefore(ring_hdr, "if (entry.quiesced)", "if (cpu_only && DomainProvesNoGpuUses())"),
              "BO-13 静默分支必须在 CPU-only 分支之前（DeviceBound 表不得走错支路）");

        Check(OrderedBefore(ctx_hdr, "::hgl::render::vulkan::BufferSlotMap buffer_slots_;",
                            "::hgl::render::vulkan::ResourceRetirementRing<BufferTag, ::hgl::render::vulkan::BufferOwner> buffer_retire_ring_;"),
              "BO-13 环必须声明在槽表之后（析构先弃登记、后毁表）");
        Check(SegmentContains(ctx_src, "uint32 GraphicsContext::PumpBufferRetirement()",
                              "return released > 0 ? static_cast<uint32>(released) : 0;",
                              "TrackerCompletionOracle oracle(device ? device->GetSubmissionTracker() : nullptr);"),
              "BO-13 泵必须现场装配设备级完成预言机");
        // rh11-gpu-geometry：资产泵与 buffer 泵是两个独立现场装配点，各自都必须绑定
        // 设备提交跟踪器。只登记上传队列时，派发端受理的渲染目标凭据永远判成 Unknown
        // （静默泄漏）；按段落计数，避免「一个泵绑了、另一个漏绑」蒙混过关。
        Check(CountInSegment(ctx_src, "uint32 GraphicsContext::PumpBufferRetirement()",
                             "return released > 0 ? static_cast<uint32>(released) : 0;",
                             "TrackerCompletionOracle oracle(device ? device->GetSubmissionTracker() : nullptr);") == 1
                  && CountInSegment(ctx_src, "uint32 GraphicsContext::PumpAssetRetirement()",
                                    "return released > 0 ? static_cast<uint32>(released) : 0;",
                                    "TrackerCompletionOracle oracle(device ? device->GetSubmissionTracker() : nullptr);") == 1,
              "BO-13 两条泵都必须覆盖设备全部在册环（只登记上传队列会漏掉渲染目标凭据）");
        Check(!SegmentContains(ctx_src, "uint32 GraphicsContext::PumpBufferRetirement()",
                               "uint32 GraphicsContext::DispatchCredentialRetires(",
                               "oracle.Add(upload->"),
              "BO-13 泵不得再长期依赖上传队列 wrapper 身份（枚举不全即静默泄漏）");
        Check(OrderedBefore(ctx_src, "PumpBufferRetirement();", "SAFE_CLEAR(module_manager)"),
              "BO-13 关闭必须在清模块之前先泵退休环");

        const char *bm_class_begin = "class GeometryDataPrivateBufferBM";
        const char *bm_class_end   = "};//class GeometryDataPrivateBufferBM";
        Check(SegmentContains(data_src, bm_class_begin, bm_class_end,
                              "BufferReleaseStatus::Failed"),
              "BO-13 只有责任已移交才允许置空句柄与观察指针（Failed 必须保留）");
        Check(SegmentContains(data_src, "IndexBuffer *GeometryData::InitIBO",
                              "ibo=CreateIndexBuffer(ic,it,name);", "return(nullptr)"),
              "BO-13 旧 IBO 退不掉时重建必须 fail-closed，不得泄漏旧身份");
    }

    // ── 14. 视图绑定身份：存活令牌必须独立于载荷内存 ──────────────────────
    //
    // 反例形态（旧实现会误判）：载荷销毁后视图仍持旧裸指针 ⇒ 解引用即 UAF；
    // 载荷在**同一地址**重建 ⇒ 旧实现按 owner_id/version 复核可能假阳性。
    // 新实现只凭存活令牌判定，两种形态都必须判失效，且全程不接触载荷内存。
    struct LivenessProbeView : public BufferView
    {
        void Bind(BufferOwner *owner) { SetBuffer(owner); }
    };

    void TestBindingIdentityFollowsLivenessToken()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 61), "BO-14 域登记必须成功");

        // 预分配一块地址，让新旧载荷严格同址构造，复现 ABA 的真实形态。
        void *const slot = ::operator new(sizeof(FakeBuffer));

        int destroyed = 0;

        FakeBuffer *first = new (slot) FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle h1 = Register(map, first);
        Check(h1.IsValid(), "BO-14 首条载荷必须登记成功");
        Check(bool(first->GetLiveness().lock()), "BO-14 存活载荷必须能锁住自己的令牌");

        const uint64_t first_uid     = first->GetUniqueID();
        const uint32_t first_version = first->GetBufferVersion();

        LivenessProbeView view;
        view.Bind(first);
        Check(view.IsBindingValid(), "BO-14 装载存活载荷时绑定必须有效");
        Check(view.GetBufferHandle() == h1, "BO-14 视图必须快照真实句柄");
        Check(view.GetBindOwnerID() == first_uid, "BO-14 视图必须快照载荷唯一身份");
        Check(view.GetBindVersion() == first_version, "BO-14 视图必须快照槽位代际");
        Check(!view.HasWindow(), "BO-14 无上传路径的载荷不得凭空出现数据窗口");

        BufferOwner *handed = nullptr;
        Check(map.ReleaseSlot(h1, handed) == BufferSlotMap::ReleaseResult::Released,
              "BO-14 载荷必须可立即释放");
        Check(handed == first, "BO-14 交出的必须是原载荷");
        first->~FakeBuffer();               // 精确析构：销毁载荷但不释放该地址
        Check(destroyed == 1, "BO-14 首条载荷必须恰好销毁一次");

        // 关键断言：载荷已死，复核**不得解引用**悬空指针，且必须判失效。
        Check(!view.IsBindingValid(),
              "BO-14 载荷销毁后绑定必须失效，且复核不得解引用悬空指针");

        // 同一地址重建一块新载荷：新对象铸造新令牌 ⇒ 旧视图仍必须失效。
        FakeBuffer *second = new (slot) FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle h2 = Register(map, second);
        Check(h2.IsValid(), "BO-14 同址重建的载荷必须能重新登记");
        Check(second->GetUniqueID() != first_uid, "BO-14 同址重建必须得到新载荷身份");
        Check(bool(second->GetLiveness().lock()), "BO-14 重建载荷必须持有自己的新令牌");

        Check(!view.IsBindingValid(),
              "BO-14 同址重建后旧视图必须判失效（ABA 不得静默命中）");
        Check(view.GetBindOwnerID() == first_uid,
              "BO-14 旧视图快照的身份不得被新载荷改写");
        Check(!view.HasWindow(), "BO-14 失效视图不得暴露数据窗口");

        // 重新绑定到新载荷后才恢复有效。
        view.Bind(second);
        Check(view.IsBindingValid(), "BO-14 重新绑定存活载荷后必须恢复有效");
        Check(view.GetBufferHandle() == h2, "BO-14 重新绑定必须快照新句柄");

        handed = nullptr;
        Check(map.ReleaseSlot(h2, handed) == BufferSlotMap::ReleaseResult::Released,
              "BO-14 重建载荷必须可释放");
        Check(handed == second, "BO-14 第二次交出的必须是重建载荷");
        second->~FakeBuffer();
        Check(destroyed == 2, "BO-14 两条载荷各自恰好销毁一次");

        ::operator delete(slot);
    }

    // 编译期钉住：VertexAttribBuffer 掩码必须带 BDA，且 device-local 变体才带 TRANSFER_DST。
    static_assert(VertexAttribBufferUsage().Has(BufferUsageFlagBits::eStorageBuffer),
                  "VertexAttribBuffer 必须能作 SSBO 查表");
    static_assert(VertexAttribBufferUsage().Has(BufferUsageFlagBits::eShaderDeviceAddress),
                  "VertexAttribBuffer 必须能取设备地址");
    static_assert(!VertexAttribBufferUsage().Has(BufferUsageFlagBits::eTransferDst),
                  "基础掩码不该带 TRANSFER_DST（只有 device-local 需要）");
    static_assert(VertexAttribBufferDeviceLocalUsage().Has(BufferUsageFlagBits::eTransferDst),
                  "device-local VertexAttribBuffer 必须可被 DMA 写入");

    // ── 15. 工厂纯化：usage 单一真源 + 不重复追踪 + 不取指针当名字 ─────────
    void TestFactoryPurityContract()
    {
        AnsiString vab_hdr, vab_src, bm_src;

        if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/VertexAttribBuffer.h"), vab_hdr)
            || !ReadSource(OS_TEXT("src/Render/Vulkan/buffer/VertexAttribBuffer.cpp"), vab_src)
            || !ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(false, "BO-15 三个源文件必须可读（从仓库根运行本测试）");
            return;
        }

        Check(strstr(vab_hdr.c_str(), "VertexAttribBufferUsage()") != nullptr
              && strstr(vab_hdr.c_str(), "VertexAttribBufferDeviceLocalUsage()") != nullptr,
              "BO-15 VertexAttribBuffer 的 usage 必须收敛成命名函数，不得各处手写掩码");

        Check(CountOccurrences(vab_src, "VK_BUFFER_USAGE_STORAGE_BUFFER_BIT") == 0,
              "BO-15 VertexAttribBuffer 工厂不得再手写 STORAGE 掩码（必须走 VertexAttribBufferUsage）");

        Check(CountOccurrences(vab_src, "buf.usage=VertexAttribBufferUsage()") == 2,
              "BO-15 两条 staged 分支都必须显式补 buf.usage（漏写会让 usage 变 0）");

        Check(CountOccurrences(bm_src, "reinterpret_cast<uintptr_t>(vb)") == 0,
              "BO-15 调试名不得取载荷指针值（不可复现且不是身份）");

        Check(!SegmentContains(bm_src, "::hgl::render::vulkan::VertexAttribBuffer *BufferManager::CreateVertexAttribBuffer(VkFormat",
                               "::hgl::render::vulkan::VertexAttribBuffer *BufferManager::CreateVertexAttribBuffer(const ::hgl::render::vulkan::ObjectNameBuilder",
                               "->TrackBuffer("),
              "BO-15 设备工厂已追踪过，BufferManager 不得重复 TrackBuffer");

        Check(SegmentContains(bm_src, "#define BUFFER_MANAGER_CREATE_BUFFER",
                              "BUFFER_MANAGER_CREATE_BUFFER(UBO)",
                              "if (!device || !buffer_slots) return(nullptr);"),
              "BO-15 UBO/SSBO/INBO 宏必须在解引用 device 之前判空");
    }

    // ── 16. 自校验访问值类型与类型化视图的失效闸门 ───────────────────────
    void TestSelfValidatingAccessValues()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 71), "BO-16 域登记必须成功");

        void *const slot = ::operator new(sizeof(FakeBuffer));
        int destroyed = 0;

        FakeBuffer *first = new (slot) FakeBuffer(BufferKind::VertexAttrib, &destroyed);
        const BufferHandle h1 = Register(map, first);
        Check(h1.IsValid(), "BO-16 载荷必须登记成功");

        int backing = 0;

        BufferAddress addr(0x1000, first);
        MappedWindow  win(&backing, sizeof(backing), first);

        Check(addr.IsValid(), "BO-16 存活载荷铸出的设备地址必须有效");
        Check(addr.Resolve() == 0x1000, "BO-16 有效地址必须原样解析");
        Check(addr.GetHandle() == h1, "BO-16 地址必须携带来源句柄");
        Check(addr.GetOwnerID() == first->GetUniqueID(), "BO-16 地址必须携带来源身份");
        Check(win.IsValid() && win.Resolve() == &backing, "BO-16 存活载荷的映射窗口必须有效");
        Check(win.Size() == sizeof(backing), "BO-16 有效窗口必须给回真实字节数");

        BufferOwner *handed = nullptr;
        Check(map.ReleaseSlot(h1, handed) == BufferSlotMap::ReleaseResult::Released,
              "BO-16 载荷必须可释放");
        Check(handed == first, "BO-16 交出的必须是原载荷");
        first->~FakeBuffer();

        Check(!addr.IsValid() && addr.Resolve() == 0,
              "BO-16 来源销毁后不得再解析出可用设备地址");
        Check(!win.IsValid() && win.Resolve() == nullptr && win.Size() == 0,
              "BO-16 来源销毁后不得再解析出可写窗口");

        // 同一地址重建：旧值必须继续失效。
        FakeBuffer *second = new (slot) FakeBuffer(BufferKind::VertexAttrib, &destroyed);
        Check(!addr.IsValid() && addr.Resolve() == 0,
              "BO-16 同址重建后旧地址值仍必须失效（ABA 不得静默命中）");
        Check(!win.IsValid() && win.Resolve() == nullptr,
              "BO-16 同址重建后旧窗口值仍必须失效");

        const BufferHandle h2 = Register(map, second);
        Check(h2.IsValid(), "BO-16 重建载荷必须能重新登记");

        BufferAddress fresh(0x2000, second);
        Check(fresh.IsValid() && fresh.Resolve() == 0x2000,
              "BO-16 重新铸出的地址必须有效");

        handed = nullptr;
        Check(map.ReleaseSlot(h2, handed) == BufferSlotMap::ReleaseResult::Released,
              "BO-16 重建载荷必须可释放");
        second->~FakeBuffer();
        Check(destroyed == 2, "BO-16 两条载荷各自恰好销毁一次");

        ::operator delete(slot);

        // 类型化视图的失效闸门与内存所有权（源码契约）。
        AnsiString tav;
        if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/TypedArrayView.h"), tav))
        {
            Check(false, "BO-16 TypedArrayView.h 必须可读（从仓库根运行本测试）");
            return;
        }

        Check(CountOccurrences(tav, "delete data_access") == 0,
              "BO-16 类型化视图不得再手写 delete 释放访问器");
        Check(strstr(tav.c_str(), "hgl::AutoDelete<DataAccessType> data_access;") != nullptr,
              "BO-16 访问器必须由 HGL 所有权工具持有");
        Check(strstr(tav.c_str(), "IsValid() const { return HasWindow() && data_access && IsOwnerAlive(); }") != nullptr,
              "BO-16 视图有效性必须包含数据源存活判定");
        Check(strstr(tav.c_str(), "!IsOwnerAlive()") != nullptr,
              "BO-16 交出自己的指针前必须复核数据源存活");
    }

    // ── 17. 生产登记事务与「登记身份」判据同源 ────────────────────────────
    //
    // 反例形态（旧实现全部会误判）：
    //   · 生产工厂提交句柄后从不回填载荷 ⇒ 生产路径 handle_ 恒无效、GetBufferVersion() 恒 0，
    //     测试里的身份与生产身份不同源；
    //   · IsBindingValid() 只看「owner_id 非 0 且令牌锁得住」⇒ 未登记但活着的载荷
    //     同样判为绑定有效，bound_version 成了没人读的死状态；
    //   · BindHandle 是无条件赋值 ⇒ 改绑会让旧句柄的全部持有者静默指向另一块分配。
    // 本用例把三件事一起钉住：登记身份由令牌承载、由生产事务一次性写入、判据真正读它。
    void TestProductionTransactionBindsIdentity()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 81), "BO-17 域登记必须成功");

        int destroyed = 0;

        // 17a. 未登记的载荷：令牌活着，但没有任何可依赖的版本身份。
        FakeBuffer *raw = new FakeBuffer(BufferKind::Index, &destroyed);
        Check(!raw->HasHandle(), "BO-17 新载荷必须处于未登记态");
        Check(raw->GetBufferVersion() == 0u, "BO-17 未登记载荷的代际必须为 0");

        LivenessProbeView raw_view;
        raw_view.Bind(raw);
        Check(raw_view.IsOwnerAlive(), "BO-17 未登记但存活的载荷必须判为活着");
        Check(!raw_view.IsBindingValid(),
              "BO-17 未登记的数据源不得被判成绑定有效（版本身份从未建立）");

        // 17b. 生产事务：容量预留 → 两阶段登记 → 回填句柄 → 盖入令牌身份。
        const BufferHandle h = CommitBufferRegistration(map, raw);
        Check(h.IsValid(), "BO-17 生产登记事务必须成功");
        Check(raw->HasHandle() && raw->GetHandle() == h,
              "BO-17 提交成功的句柄必须回填给载荷");
        Check(raw->GetBufferVersion() != 0u && raw->GetBufferVersion() == h.Generation(),
              "BO-17 载荷自报代际必须等于登记槽位的代际");
        Check(IsUsableResourceIdentity(raw->GetResourceIdentity()) &&
              SameResourceIdentity(raw->GetResourceIdentity(),MakeResourceIdentity(raw->GetObjectHandle())),
              "BO-17 资源身份必须随本体登记一起建立，且与本体句柄逐位一致");

        {
            // 注意：lock() 拿到的是强引用，持有它本身就会让令牌续命 ⇒ 用完立即出作用域。
            auto stamped = raw->GetLiveness().lock();
            Check(stamped != nullptr, "BO-17 存活载荷的令牌必须可锁定");
            Check(stamped && stamped->owner_id == raw->GetUniqueID()
                  && stamped->generation == h.Generation(),
                  "BO-17 令牌必须承载登记身份（视图据此不解引用地复核）");
        }

        raw_view.Bind(raw);       // 同一载荷，登记之后重新快照
        Check(raw_view.IsBindingValid(),
              "BO-17 同一载荷登记后必须判为绑定有效（与 17a 构成对照）");

        // 17c. 重复登记必须被拒：不能出现「表里两份身份、载荷只认一份」。
        const auto live_before = map.GetStats().live_count;
        Check(!CommitBufferRegistration(map, raw).IsValid(),
              "BO-17 已登记的载荷不得二次进表");
        Check(map.GetStats().live_count == live_before,
              "BO-17 被拒的二次登记不得占用槽位");
        Check(raw->GetHandle() == h, "BO-17 二次登记被拒后原有身份不得改变");

        // 17d. BindHandle 的一次性语义：同值幂等、异值拒绝、无效句柄拒绝。
        {
            int probe_destroyed = 0;
            FakeBuffer *probe = new FakeBuffer(BufferKind::Index, &probe_destroyed);
            const BufferHandle h2 = CommitBufferRegistration(map, probe);
            Check(h2.IsValid() && h2 != h, "BO-17 第二条载荷必须得到不同句柄");
            Check(probe->BindHandle(h2), "BO-17 同值重复绑定必须幂等成功");
            Check(!probe->BindHandle(h), "BO-17 换值重绑必须被拒");
            Check(!probe->BindHandle(BufferHandle()), "BO-17 无效句柄不得写进载荷");
            Check(probe->GetHandle() == h2 && probe->GetBufferVersion() == h2.Generation(),
                  "BO-17 被拒的绑定必须一字不改载荷身份");

            BufferOwner *probe_handed = nullptr;
            Check(map.ReleaseSlot(h2, probe_handed) == BufferSlotMap::ReleaseResult::Released,
                  "BO-17 探针载荷必须可释放");
            Check(probe_handed == probe, "BO-17 交出的必须是探针载荷");
            delete probe;
            Check(probe_destroyed == 1, "BO-17 探针载荷必须恰好销毁一次");
        }

        // 17e. 释放槽位后的分界：注册表已不认这个句柄，而令牌在载荷销毁前依旧锁得住。
        //      视图级判据到此为止 —— 「退役时让视图失效」需要退役环反向通知，属访问契约步。
        BufferOwner *handed = nullptr;
        Check(map.ReleaseSlot(h, handed) == BufferSlotMap::ReleaseResult::Released,
              "BO-17 载荷必须可释放");
        Check(handed == raw, "BO-17 交出的必须是原载荷");
        Check(!map.IsAlive(h), "BO-17 释放后注册表不得再认这个句柄");
        Check(map.PeekForDiagnostics(h) == nullptr, "BO-17 释放后不得再诊断出该载荷");
        Check(raw->GetLiveness().lock() != nullptr, "BO-17 载荷销毁前令牌必须仍然活着");
        Check(raw_view.IsBindingValid(),
              "BO-17 载荷未销毁时视图级判据仍成立（注册表侧失效留给退役环通知）");

        delete raw;
        Check(destroyed == 1, "BO-17 载荷必须恰好销毁一次");
        Check(!raw_view.IsBindingValid(), "BO-17 载荷销毁后视图必须判为失效");

        // 17f. 源码契约：生产工厂必须复用同一份登记事务，不得再自带一份提交副本。
        AnsiString bm_src;
        if (!ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(false, "BO-17 BufferManager.cpp 必须可读（从仓库根运行本测试）");
            return;
        }

        Check(CountOccurrences(bm_src, "CommitManagedRegistration(buf)") == 4,
              "BO-17 CreateIndexBuffer / Buffer 宏 / CreateDeviceBuffer / RegisterDeviceBuffer 必须经发布前登记（含生命周期记录）");
        Check(CountOccurrences(bm_src, "buffer_slots->CommitRegistration(") == 0,
              "BO-17 工厂不得再自带一份提交事务（副本会与载荷身份脱节）");
        Check(CountOccurrences(bm_src, "BindHandle(") == 0,
              "BO-17 回填句柄只由登记事务负责，工厂不得各写一份");
    }

    // ── 18. 视图访问契约 ──────────────────────────────────────────────────────
    //
    // 本用例全程不建 Vulkan 对象，因此窗口一律用「外部窗口」形态：视图指向测试
    // 自有内存，宿主载荷是 FakeBuffer —— 这正是池行段 / Arena 直写在生产里的形状，
    // 足以覆盖挂接规则、生死门、门证、访问凭证与身份交叉核对。
    //
    // 只驱动受保护入口的派生探针（生产里由 ArrayView / StructView / TypedArrayView 承担）。
    struct WindowProbeView : public BufferView
    {
        void Expose(BufferOwner *host, void *ptr, VkDeviceSize size) { AttachWindow(ptr, size, host); }
        void BindSource(BufferOwner *host) { SetBuffer(host); }
        bool Allowed() const { return AccessAllowed(); }
    };

    struct ProofProbe : public BufferViewProof
    {
        void Stamp(const BufferView *view) { SetViewProof(view); }
        bool Allowed() const { return AccessAllowed(); }
        bool Stale() const { return HasStaleProof(); }
    };

    struct StampedAccess : public RawDataAccess<uint32>
    {
        StampedAccess(size_t n, uint32 *p) : RawDataAccess<uint32>(n, p) {}
        void Stamp(const BufferView *view) { SetViewProof(view); }
    };

    // 跨线程压力：HGL 没有「当前线程 ID」API，所有者线程约束只能靠文档 + 本用例，
    // 让另一个线程持续过生死门，同时主线程销毁载荷，验证令牌复核不会踩到已释放的载荷。
    class GateStressThread : public hgl::Thread
    {
        const BufferView &view_;
        uint64 checks_ = 0;
        uint64 alive_ = 0;

    public:
        explicit GateStressThread(const BufferView &view) : view_(view) {}

        bool Execute() override
        {
            ++checks_;
            if (view_.IsOwnerAlive())
                ++alive_;
            return checks_ < 200000 && !IsStopRequested();
        }

        uint64 GetChecks() const { return checks_; }
        uint64 GetAlive() const { return alive_; }
    };

    // 进程级本体身份注册表的并发churn：每个线程反复建/毁替身载荷。
    // 失败必须可归因（不是直接崩），并由主线程核对计数与泄漏。
    class ObjectRegistryChurnThread : public hgl::Thread
    {
        const int rounds_;
        int finished_ = 0;
        int identity_failures_ = 0;

    public:
        ValueArray<ResourceIdentity> identities;

        explicit ObjectRegistryChurnThread(const int rounds) : rounds_(rounds) {}

        bool Execute() override
        {
            int destroyed = 0;

            for (int i = 0; i < rounds_; ++i)
            {
                FakeBuffer *probe = new FakeBuffer(BufferKind::General, &destroyed);

                const ResourceIdentity identity = probe->GetResourceIdentity();

                if (!IsUsableResourceIdentity(identity))
                    ++identity_failures_;
                else
                    identities.Add(identity);

                delete probe;
                ++finished_;
            }

            return false;   // 一次性任务：本轮跑完即退出
        }

        int GetFinished() const { return finished_; }
        int GetIdentityFailures() const { return identity_failures_; }
    };

    // ── BO-22：本体身份注册表的并发、唯一性与释放责任 ──────────────────────
    void TestObjectIdentityRegistryContract()
    {
        const uint32 baseline_live  = GetBufferObjectIdentityLiveCount();
        const BufferObjectRegistryStats baseline_stats = GetBufferObjectRegistryStats();

        // 22a. 登记成功即给出可用身份，且本表是 IdentityOnly 域（不可按句柄反查）。
        {
            int destroyed = 0;
            FakeBuffer probe(BufferKind::General, &destroyed);

            const BufferObjectHandle object_handle = probe.GetObjectHandle();

            Check(object_handle.IsValid(), "BO-22 载荷构造必须登记出本体身份");
            Check(IsUsableResourceIdentity(probe.GetResourceIdentity()),
                  "BO-22 本体身份必须结构有效");
            Check(GetBufferObjectIdentityDomain() != 0, "BO-22 身份域必须已绑定");
            Check(GetBufferObjectIdentityLiveCount() == baseline_live + 1,
                  "BO-22 登记必须让在世身份数 +1");

            // IdentityOnly：不向活目录暴露槽位读入口。
            Check(ResolveLiveResource<BufferObjectTag, BufferOwner>(object_handle) == nullptr,
                  "BO-22 本体身份域不得向活目录暴露可解析载荷（只发身份）");
        }

        // 22b. 析构必须让身份失效：没有泄漏的活槽。
        Check(GetBufferObjectIdentityLiveCount() == baseline_live,
              "BO-22 载荷销毁后必须释放本体身份");

        // 22c. 并发登记/释放：不崩、不产生重复身份、不泄漏。
        {
            constexpr int kThreads  = 4;
            constexpr int kRounds   = 64;

            ObjectRegistryChurnThread workers[kThreads] = {
                ObjectRegistryChurnThread(kRounds), ObjectRegistryChurnThread(kRounds),
                ObjectRegistryChurnThread(kRounds), ObjectRegistryChurnThread(kRounds)
            };

            int started = 0;

            for (int i = 0; i < kThreads; ++i)
                if (workers[i].Start())
                    ++started;

            if (Check(started == kThreads, "BO-22 前置：并发churn线程必须全部启动"))
            {
                for (int i = 0; i < kThreads; ++i)
                    StopThreadOrExit(workers[i], "BO-22 并发churn线程必须在限时内结束");
            }

            int finished = 0;
            int failures = 0;
            int identity_count = 0;

            for (int i = 0; i < kThreads; ++i)
            {
                finished += workers[i].GetFinished();
                failures += workers[i].GetIdentityFailures();
                identity_count += workers[i].identities.GetCount();
            }

            Check(started == kThreads, "BO-22 并发churn必须全部启动");
            Check(finished == kThreads * kRounds, "BO-22 并发churn必须全部完成");
            Check(failures == 0, "BO-22 并发登记不得产生无身份载荷");
            Check(identity_count == kThreads * kRounds, "BO-22 每条载荷都必须拿到身份");

            // 全量唯一性：同槽复用必须换代际，跨线程不得撞号。
            bool unique = true;

            for (int a = 0; a < kThreads && unique; ++a)
                for (int i = 0; i < workers[a].identities.GetCount() && unique; ++i)
                    for (int j = i + 1; j < workers[a].identities.GetCount(); ++j)
                        if (SameResourceIdentity(workers[a].identities[i], workers[a].identities[j]))
                        {
                            unique = false;
                            break;
                        }

            for (int a = 0; a < kThreads && unique; ++a)
                for (int b = a + 1; b < kThreads && unique; ++b)
                    for (int i = 0; i < workers[a].identities.GetCount() && unique; ++i)
                        for (int j = 0; j < workers[b].identities.GetCount(); ++j)
                            if (SameResourceIdentity(workers[a].identities[i], workers[b].identities[j]))
                            {
                                unique = false;
                                break;
                            }

            Check(unique, "BO-22 并发登记的身份必须全量唯一（含同槽复用换代际）");
            Check(GetBufferObjectIdentityLiveCount() == baseline_live,
                  "BO-22 并发churn结束后不得留下在世身份");
        }

        // 22d. 失败必须可观察：注入破坏绑定（同一载荷重复登记）不得静默吞掉。
        {
            const BufferObjectRegistryStats before = GetBufferObjectRegistryStats();

            int destroyed = 0;
            FakeBuffer *probe = new FakeBuffer(BufferKind::General, &destroyed);

            const BufferObjectHandle first = probe->GetObjectHandle();

            // 直接调用注册函数：载荷已绑定身份 ⇒ 必须拒绝且撤销本次登记。
            const BufferObjectHandle second = RegisterBufferObjectIdentity(probe);

            Check(!second.IsValid() && probe->GetObjectHandle() == first,
                  "BO-22 重复登记必须被拒且不换绑身份");
            Check(GetBufferObjectRegistryStats().registration_failures
                      == before.registration_failures + 1,
                  "BO-22 登记失败必须计入可观察计数");
            Check(GetBufferObjectIdentityLiveCount() == baseline_live + 1,
                  "BO-22 被拒的重复登记不得留下额外活槽");

            delete probe;
            Check(GetBufferObjectIdentityLiveCount() == baseline_live,
                  "BO-22 探针销毁后不得留下在世身份");
        }

        Check(GetBufferObjectRegistryStats().release_failures == baseline_stats.release_failures,
              "BO-22 正常路径不得出现释放失败");
        Check(GetBufferObjectRegistryStats().release_deferred == baseline_stats.release_deferred,
              "BO-22 正常路径不得出现推迟释放");
    }

    void TestViewAccessContract()
    {
        alignas(16) uint32 store[16] = {};
        const VkDeviceSize store_bytes = sizeof(store);

        // ── 18a. AttachWindow 的三条拒绝规则 ────────────────────────────────
        {
            int destroyed = 0;
            FakeBuffer a(BufferKind::Index, &destroyed);
            FakeBuffer b(BufferKind::Index, &destroyed);

            WindowProbeView view;
            Check(!view.IsOwnerAlive() && !view.HasWindowRecord(),
                  "BO-18 空视图（未绑定数据源）必须先判死");
            Check(!view.GetWindowToken().IsValid(), "BO-18 空视图不得铸出窗口令牌");

            view.Expose(&a, nullptr, 16);
            Check(!view.HasWindowRecord() && view.GetBuffer() == nullptr,
                  "BO-18 空指针窗口必须拒绝挂接（不留下半成品状态）");

            view.Expose(&a, store, 0);
            Check(!view.HasWindowRecord() && view.GetBuffer() == nullptr,
                  "BO-18 零长度窗口必须拒绝挂接");

            view.Expose(nullptr, store, store_bytes);
            Check(!view.HasWindowRecord() && view.GetBuffer() == nullptr,
                  "BO-18 没有宿主的窗口无法判生死，必须拒绝挂接");

            view.Expose(&a, store, store_bytes);
            Check(view.HasWindowRecord() && view.HasWindow() && view.GetBuffer() == &a,
                  "BO-18 齐平的宿主必须挂接成功并绑定身份");
            Check(view.GetBindVersion() == 0 && !view.GetBufferHandle().IsValid(),
                  "BO-18 未登记宿主仍要有可用的门（临时/暂存缓冲可读写自己的窗口）");

            view.Expose(&b, store, store_bytes);
            Check(!view.HasWindowRecord() && view.GetBuffer() == &a,
                  "BO-18 宿主与已绑定身份不一致时必须拒绝并清掉旧窗口（不得静默换主）");
        }

        // ── 18b. 判死后全线拒绝，但窗口记录仍在（区分「没挂」与「已死」）────────
        {
            int destroyed = 0;
            FakeBuffer *host = new FakeBuffer(BufferKind::Index, &destroyed);

            WindowProbeView view;
            view.Expose(host, store, store_bytes);
            Check(view.Allowed() && view.HasWindow() && view.GetWindowData() == store,
                  "BO-18 宿主存活时门必须开、窗口必须可用");
            Check(view.GetGPUBuffer() == nullptr, "BO-18 替身载荷没有 GPUBuffer");
            Check(view.Write(store, 0, 4) == false, "BO-18 无 GPUBuffer 时 Write 必须返回 false");
            Check(view.GetBindOwnerID() == host->GetUniqueID(),
                  "BO-18 绑定瞬间必须快照宿主身份（后续判据都取它，不再解引用载荷）");

            MappedWindow token = view.GetWindowToken();
            Check(token.IsValid() && token.Resolve() == store,
                  "BO-18 存活期铸出的窗口令牌必须可复核且指回同一块内存");

            delete host;
            host = nullptr;
            Check(destroyed == 1, "BO-18 测试侧删除宿主必须恰好析构一次");

            Check(!view.Allowed(), "BO-18 宿主判死后生死门必须关闭");
            Check(!view.IsOwnerAlive(), "BO-18 生死门与 IsOwnerAlive 必须同一口径");
            Check(!view.IsBindingValid(), "BO-18 宿主判死后长绑定身份必须同样失效");
            Check(view.HasWindowRecord(), "BO-18 判死不抹窗口记录：视图要能区分「没挂窗口」与「窗口已死」");
            Check(!view.HasWindow() && view.GetWindowData() == nullptr,
                  "BO-18 判死后不得再交出窗口基址");
            Check(view.GetGPUBuffer() == nullptr, "BO-18 判死后不得再交出 GPUBuffer");
            Check(view.GetBuffer() != nullptr,
                  "BO-18 GetBuffer() 按设计保留为身份出口：不做生死复核（消费方自行承担）");
            Check(!view.Write(store, 0, 4), "BO-18 判死后 Write 必须拒绝");
            view.Flush(4);   // 判死后必须 no-op 而不是踩已释放的 gpu_buf

            MappedWindow dead = view.GetWindowToken();
            Check(!dead.IsValid() && dead.Resolve() == nullptr,
                  "BO-18 判死后不得再铸出可用窗口令牌");

            // 生死门要可重复调用（一次性日志额度不影响判定本身）
            Check(!view.Allowed() && !view.Allowed(), "BO-18 反复询问生死门结论必须稳定");

            BufferViewAccess access = view.BeginAccess();
            Check(!access.IsValid() && !access.HasLease(),
                  "BO-18 判死后 BeginAccess 必须给出不可用凭证（无租约）");
        }

        // ── 18c. BeginAccess：未登记源有窗口可用性但没有租约 ────────────────────
        {
            int destroyed = 0;
            FakeBuffer host(BufferKind::Index, &destroyed);

            WindowProbeView view;
            view.Expose(&host, store, store_bytes);

            BufferViewAccess access = view.BeginAccess();
            Check(access.IsValid(), "BO-18 未登记但存活的源，窗口仍应可用");
            Check(access.IsRegistered() == false, "BO-18 未登记的源不该声称自己已登记");
            Check(!access.HasLease(), "BO-18 没有注册表就没有租约，不得假装有");
            Check(access.GetStatus() == hgl::BorrowStatus::StoreUnavailable,
                  "BO-18 未登记源的借用结论必须是 StoreUnavailable");
            Check(access.GetPayload() == nullptr, "BO-18 没有租约就没有可信载荷指针");
        }

        // ── 18d. BeginAccess：已登记源真的借到租约，并把物理回收推迟到归还之后 ──
        {
            BufferSlotMap map;
            Check(BindDeviceDomain(map, 41), "BO-18 设备域登记必须成功");

            int destroyed = 0;
            FakeBuffer *host = new FakeBuffer(BufferKind::Index, &destroyed);
            const BufferHandle handle = Register(map, host);
            Check(handle.IsValid(), "BO-18 登记必须成功");

            WindowProbeView view;
            view.Expose(host, store, store_bytes);
            Check(view.GetBufferHandle() == handle && view.GetBindVersion() == handle.Generation(),
                  "BO-18 挂接窗口时必须从登记后的载荷取到句柄与代际");

            BufferViewAccess access = view.BeginAccess();
            Check(access.IsValid() && access.HasLease() && access.IsRegistered(),
                  "BO-18 已登记源必须借到真实租约");
            Check(access.GetStatus() == hgl::BorrowStatus::Ok, "BO-18 借用结论必须是 Ok");
            Check(access.GetPayload() == host, "BO-18 租约交出的载荷必须正是宿主");
            Check(access->GetBufferKind() == BufferKind::Index, "BO-18 凭证要能安全解引用载荷");

            BufferOwner *handed = nullptr;
            Check(map.ReleaseSlot(handle, handed) == BufferSlotMap::ReleaseResult::DeferredUses,
                  "BO-18 视图租约未归还时释放必须被推迟（访问契约与退役流程的接合点）");
            Check(handed == nullptr && destroyed == 0, "BO-18 推迟期间载荷必须仍存活");
            Check(!map.IsAlive(handle), "BO-18 推迟释放后旧身份必须已失效");
            Check(view.IsOwnerAlive(), "BO-18 载荷未真正销毁前生死门仍应开着");

            ValueArray<BufferOwner *> drained;
            map.TakePendingReleased(drained);
            Check(drained.GetCount() == 0, "BO-18 租约在手时不得交出载荷");

            access.Return();
            Check(!access.IsValid() && !access.HasLease(), "BO-18 归还后凭证必须立刻判为不可用");
            access.Return();   // 幂等

            map.TakePendingReleased(drained);
            Check(drained.GetCount() == 1 && drained[0] == host,
                  "BO-18 最后一次归还必须把载荷交进待回收队列");
            for (int i = 0; i < drained.GetCount(); ++i)
                BufferLifecycleAccess::Destroy(drained[i]);
            Check(destroyed == 1, "BO-18 载荷必须恰好销毁一次");
            Check(!view.IsOwnerAlive() && !view.Allowed(),
                  "BO-18 载荷真正销毁后生死门必须关闭（句柄身份早已失效，此处靠令牌）");

            BufferSlotMap::CloseBlockers blockers;
            Check(map.TryClose(nullptr, &blockers) == BufferSlotMap::CloseResult::Closed,
                  "BO-18 租约归还且载荷回收后必须准入关闭");
        }

        // ── 18e. 门证语义：无证放行、有证判死拒绝、过期证可被识别 ───────────────
        {
            int destroyed = 0;
            FakeBuffer *host = new FakeBuffer(BufferKind::Index, &destroyed);

            WindowProbeView view;
            view.Expose(host, store, store_bytes);

            ProofProbe proof;
            Check(proof.Allowed() && !proof.Stale(),
                  "BO-18 无证访问器放行（生命周期由宿主自证，不假装更强）");

            proof.Stamp(&view);
            Check(proof.Allowed() && !proof.Stale(), "BO-18 有证且宿主存活时必须放行");

            delete host;
            Check(!proof.Allowed(), "BO-18 有证且宿主判死后必须拒绝");
            Check(proof.Stale(), "BO-18 原主已死的证必须可被识别为过期（移动路径据此重盖）");

            StampedAccess access(16, store);
            access.Stamp(&view);
            Check(!access.IsValid(), "BO-18 判死的门证要让访问器整条链拒绝");

            ProofProbe fresh;
            Check(!fresh.Stale(), "BO-18 未挂证的访问器不该声称自己过期");
        }

        // ── 18f. RawDataAccess 逐入口拒绝，引用型入口退回 scratch ───────────────
        {
            int destroyed = 0;
            FakeBuffer *host = new FakeBuffer(BufferKind::Index, &destroyed);

            WindowProbeView view;
            view.Expose(host, store, store_bytes);

            StampedAccess access(16, store);
            access.Stamp(&view);

            Check(access.IsValid() && access.Get() == store, "BO-18 存活期访问器必须正常放行");
            Check(access.Begin(2) == store + 2, "BO-18 存活期 Begin 带偏移必须可用");
            Check(access.Seek(1), "BO-18 存活期 Seek 必须可用");
            Check(access.Write(11u), "BO-18 存活期 Write 必须写入窗口");
            Check(store[1] == 11u, "BO-18 存活期写入必须落到真实内存");
            Check(access.WriteData(store, 2), "BO-18 存活期 WriteData 必须可用");
            Check(&access[0] == store, "BO-18 存活期 operator[] 必须指向窗口");

            access.End();
            delete host;

            Check(!access.IsValid(), "BO-18 判死后 IsValid 必须为 false");
            Check(access.Begin() == nullptr && access.Begin(99) == nullptr,
                  "BO-18 判死后 Begin 必须给 nullptr");
            Check(access.Get() == nullptr, "BO-18 判死后 Get 必须给 nullptr");
            Check(static_cast<uint32 *>(access) == nullptr, "BO-18 判死后指针转换必须给 nullptr");
            Check(!access.Seek(0), "BO-18 判死后 Seek 必须失败");
            Check(!access.Write(1u), "BO-18 判死后 Write 必须失败");
            Check(!access.WriteData(store, 1), "BO-18 判死后 WriteData 必须失败");

            const uint32 before = store[0];
            Check(&access[0] != store, "BO-18 判死后引用型入口必须退回 scratch（不得返回悬垂引用）");
            access[0] = 7u;
            Check(store[0] == before,
                  "BO-18 判死后的写入只能落进 scratch：静默丢弃优于踩已释放内存");
        }

        // ── 18g. 身份交叉核对：同址重建与「先捕获后登记」都必须失效 ──────────────
        {
            int destroyed = 0;

            // 先捕获、后登记：捕获时源未登记（version==0），登记后身份变化必须让旧令牌作废。
            // 载荷放在固定 slab 上：ABA 的前提是「同一块内存换了一份身份」，
            // 若靠 new/delete 是否复用同一块的运气，这条用例就会时强时弱（实测约两成跑不到）。
            alignas(FakeBuffer) unsigned char slab[sizeof(FakeBuffer)];
            FakeBuffer *late = new (slab) FakeBuffer(BufferKind::Index, &destroyed);
            WindowProbeView late_view;
            late_view.Expose(late, store, store_bytes);
            MappedWindow early = late_view.GetWindowToken();
            Check(early.IsValid(), "BO-18 未登记但存活的源可以铸出窗口令牌");

            BufferSlotMap map;
            Check(BindDeviceDomain(map, 42), "BO-18 域登记必须成功");
            const BufferHandle late_handle = Register(map, late);
            Check(!early.IsValid() && early.Resolve() == nullptr,
                  "BO-18 捕获之后才登记 ⇒ 身份中途变化，旧令牌必须作废");
            Check(late_view.IsBindingValid() == false,
                  "BO-18 既有视图的绑定快照不会因后来登记而自动更新（按设计）");

            BufferOwner *handed = nullptr;
            Check(map.ReleaseSlot(late_handle, handed) == BufferSlotMap::ReleaseResult::Released,
                  "BO-18 无在途借用时释放应立即交出载荷");
            Check(handed == static_cast<BufferOwner *>(late),
                  "BO-18 注册表交回的必须正是登记时那一份载荷");
            BufferLifecycleAccess::DestroyPlacement(handed);   // slab 存储 ⇒ 只能显式析构，delete 会踩非法块
            Check(destroyed == 1, "BO-18 显式析构后计数恰好一次（下面判死断言的前提）");

            // 同址重建（ABA）：同一块 slab 上重新构造 ⇒ 地址相同、身份与存活令牌全新。
            FakeBuffer *rebuilt = new (slab) FakeBuffer(BufferKind::Index, &destroyed);
            Check(static_cast<void *>(rebuilt) == static_cast<void *>(late),
                  "BO-18 ABA 前提：重建载荷与原判死载荷同址（由 slab 保证，不依赖分配器复用）");

            BufferAddress addr(0x1234, rebuilt);
            Check(addr.IsValid(), "BO-18 新载荷存活期铸出的地址必须可用");

            rebuilt->~FakeBuffer();

            Check(!addr.IsValid() && addr.Resolve() == 0,
                  "BO-18 同址销毁后旧地址必须拒绝（令牌不复用，旧地址不再代表同一份分配）");
            Check(!early.IsValid(), "BO-18 旧窗口令牌在同址重建后仍必须判死");
            Check(destroyed == 2, "BO-18 slab 上的两份生命周期各析构一次");
        }

        // ── 18h. 跨线程压力：主线程销毁载荷，工作线程持续过生死门 ───────────────
        {
            int destroyed = 0;
            FakeBuffer *host = new FakeBuffer(BufferKind::Index, &destroyed);

            WindowProbeView view;
            view.Expose(host, store, store_bytes);

            GateStressThread thread(view);
            Check(thread.Start(), "BO-18 压力线程必须启动成功");

            delete host;   // 与主线程「登记线程销毁载荷」最接近的时序
            StopThreadOrExit(thread, "BO-18 压力线程必须正常收束");

            Check(thread.GetChecks() > 0, "BO-18 压力线程确实反复过生死门");
            Check(thread.GetAlive() <= thread.GetChecks(), "BO-18 计数自洽");
            Check(!view.IsOwnerAlive(), "BO-18 收束后主线程读到的一致结论必须是判死");
        }

        // ── 18i. 源文本契约：生死判据只能有一处实现 ────────────────────────────
        {
            AnsiString view_src;
            if (ReadSource(OS_TEXT("src/Render/Vulkan/buffer/BufferView.cpp"), view_src))
            {
                Check(CountOccurrences(view_src, "BufferView::AccessAllowed() const") == 1,
                      "BO-18 生死门必须只有这一处实现，各处自行复述判据就会漂移");
                Check(CountOccurrences(view_src, "GetLiveness()") == 1,
                      "BO-18 存活令牌只在绑定瞬间取一次，之后不得再向载荷索取");
                Check(CountOccurrences(view_src, "AccessAllowed()") >= 5,
                      "BO-18 触达窗口/GPUBuffer 的路径必须都过生死门");
            }
            else
            {
                Check(false, "BO-18 BufferView.cpp 必须可读（从仓库根运行本测试）");
            }

            AnsiString view_h;
            if (ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/BufferView.h"), view_h))
                Check(CountOccurrences(view_h, "AccessAllowed()") >= 4,
                      "BO-18 头文件内联的写路径入口同样要过门（不能只守 .cpp 一侧）");
            else
                Check(false, "BO-18 BufferView.h 必须可读（从仓库根运行本测试）");

            AnsiString owner_src;
            if (ReadSource(OS_TEXT("src/Render/Vulkan/buffer/BufferOwner.cpp"), owner_src))
                Check(CountOccurrences(owner_src, "liveness_ = nullptr;") == 1,
                      "BO-18 析构必须先作废存活令牌，否则视图侧的门不再可靠");
            else
                Check(false, "BO-18 BufferOwner.cpp 必须可读（从仓库根运行本测试）");
        }
    }
    // ── 19. VertexAttribBuffer 家族：登记、类型守卫、释放、借用延迟、恰好一次销毁 ────────
    void TestVertexAttribBufferFamilyContract()
    {
        // 编译期钉住 VertexAttribBuffer 句柄入口的类型口径
        static_assert(std::is_same_v<decltype(((BufferManager *)nullptr)->BorrowVertexAttribBuffer(BufferHandle())),
                                     BufferBorrow>,
                      "BO-19 BorrowVertexAttribBuffer 必须返回带租约借用");
        static_assert(std::is_same_v<decltype(((BufferManager *)nullptr)->ReleaseVertexAttribBuffer(BufferHandle())),
                                     BufferReleaseStatus>,
                      "BO-19 ReleaseVertexAttribBuffer 必须区分 Released/Accepted/Failed");

        BufferSlotMap map;
        Check(BindDeviceDomain(map, 90), "BO-19 域登记必须成功");

        int destroyed = 0;

        // ── 创建与登记（身份同源）──
        FakeBuffer *vab = new FakeBuffer(BufferKind::VertexAttrib, &destroyed);
        const BufferHandle h = Register(map, vab);
        Check(h.IsValid(), "BO-19 VertexAttribBuffer 登记必须成功");
        Check(vab->HasHandle() && vab->GetHandle() == h, "BO-19 登记后载荷必须持有同源句柄");
        Check(vab->GetBufferKind() == BufferKind::VertexAttrib, "BO-19 判别位必须是 VertexAttrib");

        // ── 类型守卫：VertexAttribBuffer 不得被当 IBO 借用 ──
        {
            BufferBorrow wrong = BorrowIndexOnly(map, h);
            Check(!wrong, "BO-19 按 IBO 借用 VertexAttribBuffer 必须被拒");
        }

        // ── 正确借用 ──
        BufferBorrow borrow(map, h);
        Check(borrow.IsValid(), "BO-19 VertexAttribBuffer 借用必须成功");
        Check(borrow->GetBufferKind() == BufferKind::VertexAttrib, "BO-19 借用载荷必须是 VertexAttribBuffer");

        // ── 借用未归还时释放 ⇒ DeferredUses ──
        BufferOwner *handed = nullptr;
        auto rr = map.ReleaseSlot(h, handed);
        Check(rr == BufferSlotMap::ReleaseResult::DeferredUses,
              "BO-19 借用未归还时释放必须推迟（DeferredUses）");
        Check(destroyed == 0, "BO-19 推迟期间不得销毁");

        // ── 归还借用后取走待回收载荷 ⇒ 恰好一次销毁 ──
        borrow.Reset();
        ValueArray<BufferOwner *> drained;
        map.TakePendingReleased(drained);
        Check(drained.GetCount() == 1, "BO-19 归还后必须交出一份载荷");
        for (int i = 0; i < drained.GetCount(); ++i)
            BufferLifecycleAccess::Destroy(drained[i]);
        Check(destroyed == 1, "BO-19 载荷必须恰好销毁一次");

        // ── 失效句柄拒绝 ──
        BufferBorrow stale(map, h);
        Check(!stale, "BO-19 已释放句柄不得再借出");

        // ── 同址重建：旧句柄继续失效 ──
        FakeBuffer *vab2 = new FakeBuffer(BufferKind::VertexAttrib, &destroyed);
        const BufferHandle h2 = Register(map, vab2);
        Check(h2.IsValid() && h2 != h, "BO-19 重建必须获得新句柄");
        BufferBorrow old(map, h);
        Check(!old, "BO-19 旧句柄在同址重建后仍必须失效");

        // 清理
        BufferOwner *out = nullptr;
        map.ReleaseSlot(h2, out);
        Check(out == vab2, "BO-19 释放必须交出原载荷");
        BufferLifecycleAccess::Destroy(vab2);

        // ── 源码契约：CreateVertexAttribBuffer 必须走 CommitBufferRegistration，不得 rm_buffers.Add ──
        AnsiString bm_src;
        if (ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(SegmentContains(bm_src, "::hgl::render::vulkan::VertexAttribBuffer *BufferManager::CreateVertexAttribBuffer(VkFormat",
                                  "::hgl::render::vulkan::VertexAttribBuffer *BufferManager::CreateVertexAttribBuffer(const ::hgl::render::vulkan::ObjectNameBuilder",
                                  "CommitManagedRegistration("),
                  "BO-19 CreateVertexAttribBuffer 必须经发布前登记（不得绕过生命周期权威）");
            Check(!SegmentContains(bm_src, "::hgl::render::vulkan::VertexAttribBuffer *BufferManager::CreateVertexAttribBuffer(VkFormat",
                                   "::hgl::render::vulkan::VertexAttribBuffer *BufferManager::CreateVertexAttribBuffer(const ::hgl::render::vulkan::ObjectNameBuilder",
                                   "rm_buffers.Add("),
                  "BO-19 CreateVertexAttribBuffer 不得再走 rm_buffers（所有权已迁至句柄表）");
        }
        else
            Check(false, "BO-19 BufferManager.cpp 必须可读（从仓库根运行本测试）");
    }

    void TestDeviceFamilyContract()
    {
        // 编译期钉住 Buffer 句柄入口的类型口径
        static_assert(std::is_same_v<decltype(((BufferManager *)nullptr)->BorrowDeviceBuffer(BufferHandle())),
                                     BufferBorrow>,
                      "BO-20 BorrowDeviceBuffer 必须返回带租约借用");
        static_assert(std::is_same_v<decltype(((BufferManager *)nullptr)->ReleaseDeviceBuffer(BufferHandle())),
                                     BufferReleaseStatus>,
                      "BO-20 ReleaseDeviceBuffer 必须区分 Released/Accepted/Failed");

        BufferSlotMap map;
        Check(BindDeviceDomain(map, 91), "BO-20 域登记必须成功");

        int destroyed = 0;

        // ── 创建与登记（身份同源）──
        FakeBuffer *dev = new FakeBuffer(BufferKind::General, &destroyed);
        const BufferHandle h = Register(map, dev);
        Check(h.IsValid(), "BO-20 Buffer 登记必须成功");
        Check(dev->HasHandle() && dev->GetHandle() == h, "BO-20 登记后载荷必须持有同源句柄");
        Check(dev->GetBufferKind() == BufferKind::General, "BO-20 判别位必须是 General");

        // ── 类型守卫：Device 不得被当 IBO 借用 ──
        {
            BufferBorrow wrong = BorrowIndexOnly(map, h);
            Check(!wrong, "BO-20 按 IBO 借用 Buffer 必须被拒");
        }

        // ── 正确借用 ──
        BufferBorrow borrow(map, h);
        Check(borrow.IsValid(), "BO-20 Buffer 借用必须成功");
        Check(borrow->GetBufferKind() == BufferKind::General, "BO-20 借用载荷必须是 General");

        // ── 借用未归还时释放 ⇒ DeferredUses ──
        BufferOwner *handed = nullptr;
        auto rr = map.ReleaseSlot(h, handed);
        Check(rr == BufferSlotMap::ReleaseResult::DeferredUses,
              "BO-20 借用未归还时释放必须推迟（DeferredUses）");
        Check(destroyed == 0, "BO-20 推迟期间不得销毁");

        // ── 归还借用后取走待回收载荷 ⇒ 恰好一次销毁 ──
        borrow.Reset();
        ValueArray<BufferOwner *> drained;
        map.TakePendingReleased(drained);
        Check(drained.GetCount() == 1, "BO-20 归还后必须交出一份载荷");
        for (int i = 0; i < drained.GetCount(); ++i)
            BufferLifecycleAccess::Destroy(drained[i]);
        Check(destroyed == 1, "BO-20 载荷必须恰好销毁一次");

        // ── 失效句柄拒绝 ──
        BufferBorrow stale(map, h);
        Check(!stale, "BO-20 已释放句柄不得再借出");

        // ── 同址重建：旧句柄继续失效 ──
        FakeBuffer *dev2 = new FakeBuffer(BufferKind::General, &destroyed);
        const BufferHandle h2 = Register(map, dev2);
        Check(h2.IsValid() && h2 != h, "BO-20 重建必须获得新句柄");
        BufferBorrow old(map, h);
        Check(!old, "BO-20 旧句柄在同址重建后仍必须失效");

        // 清理
        BufferOwner *out = nullptr;
        map.ReleaseSlot(h2, out);
        Check(out == dev2, "BO-20 释放必须交出原载荷");
        BufferLifecycleAccess::Destroy(dev2);

        // ── 源码契约：宏必须走 CommitBufferRegistration，不得 rm_buffers.Add ──
        AnsiString bm_src;
        if (ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(SegmentContains(bm_src, "#define BUFFER_MANAGER_CREATE_BUFFER(name)",
                                  "BUFFER_MANAGER_CREATE_BUFFER(UBO)",
                                  "CommitManagedRegistration("),
                  "BO-20 Buffer 宏必须经发布前登记");
            Check(!SegmentContains(bm_src, "#define BUFFER_MANAGER_CREATE_BUFFER(name)",
                                   "BUFFER_MANAGER_CREATE_BUFFER(UBO)",
                                   "rm_buffers.Add("),
                  "BO-20 Buffer 宏不得再走 rm_buffers");
            Check(SegmentContains(bm_src, "#define BUFFER_MANAGER_CREATE_BUFFER(name)",
                                  "BUFFER_MANAGER_CREATE_BUFFER(UBO)",
                                  "->TrackBuffer("),
                  "BO-20 Buffer 宏必须保留 TrackBuffer 调试追踪");
        }
        else
            Check(false, "BO-20 BufferManager.cpp 必须可读（从仓库根运行本测试）");
    }

    // ── 21. Device 家族门控访问面 ─────────────────────────────────────────
    //
    // 验证 GetDeviceBufferAddress / MapDeviceBuffer / UnmapDeviceBuffer / WriteDeviceBuffer
    // 的自校验值生命周期（Device 载荷）与源码契约。

    void TestDeviceAccessContract()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 91), "BO-21 域登记必须成功");

        void *const slot = ::operator new(sizeof(FakeBuffer));
        int destroyed = 0;

        FakeBuffer *dev_buf = new (slot) FakeBuffer(BufferKind::General, &destroyed);
        const BufferHandle h = Register(map, dev_buf);
        Check(h.IsValid(), "BO-21 Device 载荷必须登记成功");

        int backing = 0;

        // 铸出自校验值（模拟 GetDeviceBufferAddress / MapDeviceBuffer 的产出）。
        BufferAddress addr(0xDEAD0000ULL, dev_buf);
        MappedWindow  win(&backing, sizeof(backing), dev_buf);

        Check(addr.IsValid(), "BO-21 存活 Device 载荷铸出的地址必须有效");
        Check(addr.Resolve() == 0xDEAD0000ULL, "BO-21 有效地址必须原样解析");
        Check(addr.GetHandle() == h, "BO-21 地址必须携带来源句柄");
        Check(win.IsValid() && win.Resolve() == &backing, "BO-21 存活 Device 载荷的映射窗口必须有效");
        Check(win.Size() == sizeof(backing), "BO-21 有效窗口必须给回真实字节数");

        // 销毁后自校验失效。
        BufferOwner *handed = nullptr;
        Check(map.ReleaseSlot(h, handed) == BufferSlotMap::ReleaseResult::Released,
              "BO-21 Device 载荷必须可释放");
        dev_buf->~FakeBuffer();

        Check(!addr.IsValid() && addr.Resolve() == 0,
              "BO-21 Device 载荷销毁后地址必须失效");
        Check(!win.IsValid() && win.Resolve() == nullptr && win.Size() == 0,
              "BO-21 Device 载荷销毁后映射窗口必须失效");

        // 同址重建：旧值继续失效（ABA 防护）。
        FakeBuffer *rebuilt = new (slot) FakeBuffer(BufferKind::General, &destroyed);
        Check(!addr.IsValid() && addr.Resolve() == 0,
              "BO-21 同址重建后旧 Device 地址仍必须失效");
        Check(!win.IsValid() && win.Resolve() == nullptr,
              "BO-21 同址重建后旧 Device 窗口仍必须失效");

        const BufferHandle h2 = Register(map, rebuilt);
        Check(h2.IsValid(), "BO-21 重建 Device 载荷必须能重新登记");

        BufferAddress fresh(0xBEEF0000ULL, rebuilt);
        Check(fresh.IsValid() && fresh.Resolve() == 0xBEEF0000ULL,
              "BO-21 重新铸出的 Device 地址必须有效");

        handed = nullptr;
        Check(map.ReleaseSlot(h2, handed) == BufferSlotMap::ReleaseResult::Released,
              "BO-21 重建 Device 载荷必须可释放");
        rebuilt->~FakeBuffer();
        Check(destroyed == 2, "BO-21 两条 Device 载荷各自恰好销毁一次");

        ::operator delete(slot);

        // 类型守卫：非 Device 载荷不得通过 BorrowDeviceBuffer（访问面前置条件）。
        {
            BufferSlotMap tmap;
            BindDeviceDomain(tmap, 92);
            int tc = 0;
            FakeBuffer *ibo = new FakeBuffer(BufferKind::Index, &tc);
            const BufferHandle ih = Register(tmap, ibo);
            Check(ih.IsValid(), "BO-21 IBO 载荷登记成功");
            BufferBorrow b = BufferBorrow::Borrow(tmap, ih);
            Check(b && b->GetBufferKind() == BufferKind::Index,
                  "BO-21 通用 Borrow 可取 IBO（类型守卫在 BorrowDeviceBuffer 层）");
            b.Reset();
            BufferOwner *th = nullptr;
            tmap.ReleaseSlot(ih, th);
            BufferLifecycleAccess::Destroy(ibo);
        }

        // 源码契约：四个门控访问入口必须存在且经 BorrowDeviceBuffer。
        AnsiString bm_src;
        if (ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(SegmentContains(bm_src, "BufferAddress BufferManager::GetDeviceBufferAddress(",
                                  "MappedWindow BufferManager::MapDeviceBuffer(",
                                  "BorrowDeviceBuffer(handle)"),
                  "BO-21 GetDeviceBufferAddress 必须经 BorrowDeviceBuffer");
            Check(SegmentContains(bm_src, "MappedWindow BufferManager::MapDeviceBuffer(",
                                  "void BufferManager::UnmapDeviceBuffer(",
                                  "BorrowDeviceBuffer(handle)"),
                  "BO-21 MapDeviceBuffer 必须经 BorrowDeviceBuffer");
            Check(SegmentContains(bm_src, "void BufferManager::UnmapDeviceBuffer(",
                                  "bool BufferManager::WriteDeviceBuffer(",
                                  "BorrowDeviceBuffer(handle)"),
                  "BO-21 UnmapDeviceBuffer 必须经 BorrowDeviceBuffer");
            Check(SegmentContains(bm_src, "bool BufferManager::WriteDeviceBuffer(",
                                  "// ── 通用 Release",
                                  "BorrowDeviceBuffer(handle)"),
                  "BO-21 WriteDeviceBuffer 必须经 BorrowDeviceBuffer");
            Check(SegmentContains(bm_src, "BufferAddress BufferManager::GetDeviceBufferAddress(",
                                  "MappedWindow BufferManager::MapDeviceBuffer(",
                                  "GetBufferDeviceAddress(borrow->GetBuffer())"),
                  "BO-21 BDA 必须从借用的 VkBuffer 查询");
            Check(SegmentContains(bm_src, "MappedWindow BufferManager::MapDeviceBuffer(",
                                  "void BufferManager::UnmapDeviceBuffer(",
                                  "MappedWindow(ptr, size, db)"),
                  "BO-21 映射窗口必须携带借用载荷身份");
        }
        else
            Check(false, "BO-21 BufferManager.cpp 必须可读（从仓库根运行本测试）");
    }
    // ── 22. 通用 Device 工厂与 VkBuffer 门控（rh4-dc-infra）────────────────────
    void TestDeviceGenericFactoryContract()
    {
        // 22a. 源码契约：通用工厂必须经共享登记事务，失败就地销毁。
        AnsiString bm_src;
        if (!ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(false, "BO-22 BufferManager.cpp 必须可读");
            return;
        }

        Check(SegmentContains(bm_src,
                              "BufferHandle BufferManager::CreateDeviceBuffer(",
                              "device->TrackBuffer(",
                              "CommitManagedRegistration(buf)"),
              "BO-22 通用工厂必须经发布前登记");
        Check(SegmentContains(bm_src,
                              "BufferHandle BufferManager::CreateDeviceBuffer(",
                              "device->TrackBuffer(",
                              "BufferLifecycleAccess::Destroy(buf);"),
              "BO-22 登记失败必须就地销毁，不留半登记");
        Check(SegmentContains(bm_src,
                              "BufferHandle BufferManager::CreateDeviceBuffer(",
                              "device->TrackBuffer(",
                              "return BufferHandle();"),
              "BO-22 失败路径必须返回无效句柄");

        // 22b. VkBuffer 门控：借用失败 ⇒ VK_NULL_HANDLE。
        Check(SegmentContains(bm_src,
                              "VkBuffer BufferManager::GetDeviceVkBuffer(",
                              "BufferAddress BufferManager::GetDeviceBufferAddressAligned16(",
                              "return VK_NULL_HANDLE;"),
              "BO-22 GetDeviceVkBuffer 借用失败必须返回 VK_NULL_HANDLE");
        Check(SegmentContains(bm_src,
                              "VkBuffer BufferManager::GetDeviceVkBuffer(",
                              "BufferAddress BufferManager::GetDeviceBufferAddressAligned16(",
                              "borrow->GetBuffer()"),
              "BO-22 GetDeviceVkBuffer 成功路径必须取借用载荷的 VkBuffer");

        // 22c. Aligned16 BDA 门控。
        Check(SegmentContains(bm_src,
                              "BufferAddress BufferManager::GetDeviceBufferAddressAligned16(",
                              "// ── Buffer 通用句柄工厂",
                              "GetBufferDeviceAddressAligned16(borrow->GetBuffer())"),
              "BO-22 Aligned16 必须路由到设备的对齐校验版");
        Check(SegmentContains(bm_src,
                              "BufferAddress BufferManager::GetDeviceBufferAddressAligned16(",
                              "// ── Buffer 通用句柄工厂",
                              "BufferAddress(addr, borrow.Get())"),
              "BO-22 Aligned16 必须携带借用载荷身份");

        // 22d. 运行期：无效句柄 ⇒ 空借用 ⇒ 门控值全空。
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 99), "BO-22 域登记必须成功");
        BufferHandle invalid;
        BufferBorrow borrow = BufferBorrow::Borrow(map, invalid);
        Check(!borrow, "BO-22 无效句柄必须产生空借用");

        // 22e. 运行期：FakeBuffer 登记后借用成功，GetBuffer() 为 VK_NULL_HANDLE（替身无真实 VkBuffer）。
        int destroyed = 0;
        FakeBuffer *fake = new FakeBuffer(BufferKind::General, &destroyed);
        BufferHandle h = Register(map, fake);
        Check(h.IsValid(), "BO-22 替身登记必须成功");
        BufferBorrow live = BufferBorrow::Borrow(map, h);
        Check(live.IsValid(), "BO-22 登记后借用必须成功");
        if (live)
        {
            Check(live->GetBuffer() == VK_NULL_HANDLE, "BO-22 替身 VkBuffer 为空（无真实 GPU 分配）");
            Check(live->GetBufferKind() == BufferKind::General, "BO-22 替身类型必须为 General");
        }

        // 22f. 释放后借用失效。
        live.Reset();
        BufferOwner *handed_over = nullptr;
        Check(map.ReleaseSlot(h, handed_over) == BufferSlotMap::ReleaseResult::Released,
              "BO-22 无借用时释放必须成功");
        BufferLifecycleAccess::Destroy(handed_over);
        BufferBorrow dead = BufferBorrow::Borrow(map, h);
        Check(!dead, "BO-22 释放后借用必须失效");
        Check(destroyed == 1, "BO-22 释放必须恰好销毁一次");
    }

    void TestRegisterExternalBufferContract()
    {
        // 23a. 源码契约：外部登记必须经容量预留 + 共享事务，失败不销毁载荷。
        AnsiString bm_src;
        if (!ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(false, "BO-23 BufferManager.cpp 必须可读");
            return;
        }

        Check(SegmentContains(bm_src,
                              "BufferHandle BufferManager::RegisterDeviceBuffer(",
                              "// ── 通用 Release",
                              "ReserveSlotCapacityForRegistration()"),
              "BO-23 外部登记必须经容量预留");
        Check(SegmentContains(bm_src,
                              "BufferHandle BufferManager::RegisterDeviceBuffer(",
                              "// ── 通用 Release",
                              "CommitManagedRegistration(buf)"),
              "BO-23 外部登记必须经发布前登记");
        Check(!SegmentContains(bm_src,
                               "BufferHandle BufferManager::RegisterDeviceBuffer(",
                               "// ── 通用 Release",
                               "delete buf"),
              "BO-23 登记失败不得销毁载荷（所有权仍归调用方）");

        // 23b. 运行期：FakeBuffer 外部登记 → 借用成功 → 释放后失效。
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 100), "BO-23 域登记必须成功");
        int destroyed = 0;
        FakeBuffer *fake = new FakeBuffer(BufferKind::General, &destroyed);
        BufferHandle h = Register(map, fake);
        Check(h.IsValid(), "BO-23 外部登记必须返回有效句柄");
        BufferBorrow live = BufferBorrow::Borrow(map, h);
        Check(live.IsValid(), "BO-23 登记后借用必须成功");
        Check(live->GetBufferKind() == BufferKind::General, "BO-23 类型必须为 General");

        // 23c. 释放后借用失效，载荷恰好销毁一次。
        live.Reset();
        BufferOwner *handed_over = nullptr;
        Check(map.ReleaseSlot(h, handed_over) == BufferSlotMap::ReleaseResult::Released,
              "BO-23 无借用时释放必须成功");
        BufferLifecycleAccess::Destroy(handed_over);
        BufferBorrow dead = BufferBorrow::Borrow(map, h);
        Check(!dead, "BO-23 释放后借用必须失效");
        Check(destroyed == 1, "BO-23 释放必须恰好销毁一次");
    }

    void TestIndirectBufferAccessContract()
    {
        // 24a. 源码契约：Indirect 门控三件套必须存在且类型守卫正确。
        AnsiString bm_src;
        if (!ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(false, "BO-24 BufferManager.cpp 必须可读");
            return;
        }

        Check(SegmentContains(bm_src,
                              "BufferBorrow BufferManager::BorrowIndirectBuffer(",
                              "// ── Buffer 通用句柄工厂",
                              "BufferKind::Indirect"),
              "BO-24 BorrowIndirectBuffer 必须含 Indirect 类型守卫");
        Check(SegmentContains(bm_src,
                              "VkBuffer BufferManager::GetIndirectVkBuffer(",
                              "// ── Buffer 通用句柄工厂",
                              "BorrowIndirectBuffer(handle)"),
              "BO-24 GetIndirectVkBuffer 必须委托 BorrowIndirectBuffer");
        Check(SegmentContains(bm_src,
                              "BufferAddress BufferManager::GetIndirectBufferAddressAligned16(",
                              "// ── Buffer 通用句柄工厂",
                              "BorrowIndirectBuffer(handle)"),
              "BO-24 GetIndirectBufferAddressAligned16 必须委托 BorrowIndirectBuffer");

        // 24b. 运行期：Indirect 载荷登记 → 借用成功 → Device 守卫拒绝。
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 200), "BO-24 域登记必须成功");
        int destroyed = 0;
        FakeBuffer *fake = new FakeBuffer(BufferKind::Indirect, &destroyed);
        BufferHandle h = Register(map, fake);
        Check(h.IsValid(), "BO-24 Indirect 登记必须返回有效句柄");
        BufferBorrow live = BufferBorrow::Borrow(map, h);
        Check(live.IsValid(), "BO-24 登记后借用必须成功");
        Check(live->GetBufferKind() == BufferKind::Indirect, "BO-24 类型必须为 Indirect");

        // 24c. Device 守卫拒绝 Indirect 载荷（与生产 BorrowDeviceBuffer 同构）。
        Check(live->GetBufferKind() != BufferKind::General,
              "BO-24 Indirect 载荷不得通过 Device 类型守卫");

        // 24d. 释放后借用失效，载荷恰好销毁一次。
        live.Reset();
        BufferOwner *handed_over = nullptr;
        Check(map.ReleaseSlot(h, handed_over) == BufferSlotMap::ReleaseResult::Released,
              "BO-24 无借用时释放必须成功");
        BufferLifecycleAccess::Destroy(handed_over);
        BufferBorrow dead = BufferBorrow::Borrow(map, h);
        Check(!dead, "BO-24 释放后借用必须失效");
        Check(destroyed == 1, "BO-24 释放必须恰好销毁一次");

        // 24e. 源码契约：GPUCullSystem 7 处 Indirect 访问已全部门控。
        AnsiString cull_src;
        if (!ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull_src))
        {
            Check(false, "BO-24 GPUCullSystem.cpp 必须可读");
            return;
        }
        Check(CountOccurrences(cull_src, "indirect_commands_buffer_->GetVkBuffer()") == 0,
              "BO-24 GPUCullSystem 不得残留 Indirect 裸 GetVkBuffer");
        Check(CountOccurrences(cull_src, "indirect_commands_buffer_->GetBuffer()") == 0,
              "BO-24 GPUCullSystem 不得残留 Indirect 裸 GetBuffer");
        Check(CountOccurrences(cull_src, "GetIndirectVkBuffer(indirect_commands_handle_)") == 6,
              "BO-24 GPUCullSystem 必须有 6 处 GetIndirectVkBuffer 门控");
        Check(CountOccurrences(cull_src, "GetIndirectBufferAddressAligned16(indirect_commands_handle_)") == 1,
              "BO-24 GPUCullSystem 必须有 1 处 GetIndirectBufferAddressAligned16 门控");
    }

    // ── BO-41：托管缓冲重建必须等待管理侧受理退休，禁止直接 delete ────────────
    //
    // HZB 缓冲所有权移交给 buffer_slots 后，缩放/重建必须检查退休结果：Failed
    // 时保留旧句柄并短路重建，Released/Accepted 才能丢弃本地引用。
    void TestManagedBufferRebuildContract()
    {
        AnsiString cull_src;
        if (!ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull_src))
        {
            Check(false, "BO-41 GPUCullSystem.cpp 必须可读");
            return;
        }

        Check(SegmentContains(cull_src,
                              "bool GPUCullSystem::ReleaseHZBDepthBuffer()",
                              "void GPUCullSystem::OnResize(",
                              "buffer_manager_->ReleaseDeviceBuffer(hzb_depth_handle_)")
                  && SegmentContains(cull_src,
                                     "bool GPUCullSystem::ReleaseHZBDepthBuffer()",
                                     "void GPUCullSystem::OnResize(",
                                     "BufferReleaseStatus::Failed")
                  && SegmentContains(cull_src,
                                     "bool GPUCullSystem::ReleaseHZBDepthBuffer()",
                                     "void GPUCullSystem::OnResize(",
                                     "return false;"),
              "BO-41 HZB 释放必须检查三态，Failed 时保留句柄并报告未受理");
        Check(SegmentContains(cull_src,
                              "if (status == scene::BufferReleaseStatus::Failed)",
                              "hzb_depth_buffer_ = nullptr;",
                              "return false;"),
              "BO-41 Failed 分支必须先返回，不能清除 HZB 本地所有权信息");
        Check(!SegmentContains(cull_src,
                              "bool GPUCullSystem::ReleaseHZBDepthBuffer()",
                              "void GPUCullSystem::OnResize(",
                              "SAFE_CLEAR(hzb_depth_buffer_)"),
              "BO-41 托管 HZB 释放 helper 不得直接删除缓冲");
        Check(CountInSegment(cull_src,
                             "bool GPUCullSystem::ReleaseHZBDepthBuffer()",
                             "void GPUCullSystem::OnResize(",
                             "hzb_depth_handle_ = BufferHandle();") == 1,
              "BO-41 只有退休受理后才能复位旧 HZB 句柄");

        Check(CountInSegment(cull_src,
                             "void GPUCullSystem::OnResize(",
                             "void GPUCullSystem::InvalidateHistory()",
                             "const bool retired = ReleaseHZBDepthBuffer();") == 1
                  && SegmentContains(cull_src,
                                     "void GPUCullSystem::OnResize(",
                                     "void GPUCullSystem::InvalidateHistory()",
                                     "hzb_width_ = retired ? extent.width : 0;"),
              "BO-41 OnResize 必须在释放失败时保留旧 HZB 责任");
        Check(!SegmentContains(cull_src,
                               "void GPUCullSystem::OnResize(",
                               "void GPUCullSystem::InvalidateHistory()",
                               "SAFE_CLEAR(hzb_depth_buffer_)"),
              "BO-41 OnResize 不得对托管 HZB 使用直接删除兜底");
        Check(CountInSegment(cull_src,
                             "bool GPUCullSystem::EnsureHZBResources()",
                             "hzb_depth_handle_ = buffer_manager_->RegisterDeviceBuffer(hzb_depth_buffer_);",
                             "if (!ReleaseHZBDepthBuffer())") == 1,
              "BO-41 HZB 重建必须在旧缓冲释放失败时短路");
        Check(!SegmentContains(cull_src,
                               "bool GPUCullSystem::EnsureHZBResources()",
                               "hzb_depth_handle_ = buffer_manager_->RegisterDeviceBuffer(hzb_depth_buffer_);",
                               "SAFE_CLEAR(hzb_depth_buffer_)"),
              "BO-41 托管 HZB 重建前不得直接删除旧缓冲");
    }

    // ── BO-42：Shutdown 只能在退休受理后清身份，失败项须可重试/由上下文收敛 ──
    void TestManagedBufferShutdownContract()
    {
        AnsiString cull_src;
        AnsiString part_src;
        AnsiString part_hdr;
        if (!ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull_src)
            || !ReadSource(OS_TEXT("src/ecs/support/cull/PartHistoryVisibilityBuffer.cpp"), part_src)
            || !ReadSource(OS_TEXT("inc/hgl/ecs/support/cull/PartHistoryVisibilityBuffer.h"), part_hdr))
        {
            Check(false, "BO-42 cull shutdown source files must be readable");
            return;
        }

        Check(SegmentContains(cull_src,
                              "template<typename BufferT>",
                              "// Push constants",
                              "BufferReleaseStatus::Failed")
                  && SegmentContains(cull_src,
                                     "template<typename BufferT>",
                                     "// Push constants",
                                     "buffer = nullptr;"),
              "BO-42 GPUCull shutdown helper must check retirement status before clearing identity");
        Check(SegmentContains(cull_src,
                              "if (status == scene::BufferReleaseStatus::Failed)",
                              "buffer = nullptr;",
                              "return false;"),
              "BO-42 GPUCull helper must return on Failed before clearing the pointer");
        Check(SegmentContains(cull_src,
                              "void GPUCullSystem::Shutdown()",
                              "GPUCullSystem::~GPUCullSystem()",
                              "shutdown_resources_pending_ = !buffers_retired;")
                  && SegmentContains(cull_src,
                                     "void GPUCullSystem::Shutdown()",
                                     "GPUCullSystem::~GPUCullSystem()",
                                     "Shutdown incomplete"),
              "BO-42 GPUCull must report and retain failed retirements");
        Check(SegmentContains(cull_src,
                              "GPUCullSystem::~GPUCullSystem()",
                              "bool GPUCullSystem::Initialize(",
                              "if (!shutdown_resources_pending_)")
                  && SegmentContains(cull_src,
                                     "bool GPUCullSystem::EnsureInitialized()",
                                     "if (initialized_)",
                                     "if (shutdown_resources_pending_)"),
              "BO-42 destructor must not blindly retry through a manager that may already be closed");
        Check(!SegmentContains(cull_src,
                                      "void GPUCullSystem::Shutdown()",
                                      "GPUCullSystem::~GPUCullSystem()",
                                      "buffer_manager_->Release("),
              "BO-42 pending shutdown must block reinitialization and direct releases must be centralized");
        Check(CountInSegment(cull_src,
                             "bool GPUCullSystem::EnsureInitialized()",
                             "bool GPUCullSystem::CreateComputePipeline()",
                             "cleanup_failed_initialization();") == 4,
              "BO-42 partial GPUCull initialization must retire any resources already registered");

        Check(SegmentContains(part_hdr,
                              "bool Initialize(::hgl::render::vulkan::Device *device,",
                              "bool RecordClearWriteBuffer(",
                              "bool Shutdown();")
                  && SegmentContains(part_src,
                                     "bool PartHistoryVisibilityBuffer::Shutdown()",
                                     "bool PartHistoryVisibilityBuffer::RecordClearWriteBuffer(",
                                     "BufferReleaseStatus::Failed")
                  && !SegmentContains(part_src,
                                      "bool PartHistoryVisibilityBuffer::Shutdown()",
                                      "bool PartHistoryVisibilityBuffer::RecordClearWriteBuffer(",
                                      "SAFE_CLEAR(buffers_[i])"),
              "BO-42 part-history shutdown must report Failed and never directly delete managed buffers");
        Check(SegmentContains(part_src,
                              "if(status == scene::BufferReleaseStatus::Failed)",
                              "buffers_[i] = nullptr;",
                              "continue;"),
              "BO-42 part-history failure branch must preserve its buffer and handle");
        Check(SegmentContains(part_src,
                              "bool PartHistoryVisibilityBuffer::Initialize(",
                              "bool PartHistoryVisibilityBuffer::Shutdown()",
                              "if(!Shutdown())")
                  && SegmentContains(part_src,
                                     "bool PartHistoryVisibilityBuffer::Shutdown()",
                                     "bool PartHistoryVisibilityBuffer::RecordClearWriteBuffer(",
                                     "retired_all = false;"),
              "BO-42 part-history reinitialization must stop while prior retirement remains unaccepted");
    }

    // ── BO-25：消费者迁移契约（跨系统借用 + 间接绘制逃逸消除）──────────────────
    void TestConsumerMigrationContract()
    {
        // 25a：PipelineMaterialRenderer 间接绘制必须经门控，不得残留裸指针逃逸
        AnsiString pmr_src;
        if (!ReadSource(OS_TEXT("src/ecs/support/pipeline/PipelineMaterialRenderer.cpp"), pmr_src))
        {
            Check(false, "BO-25 PipelineMaterialRenderer.cpp 必须可读");
            return;
        }
        Check(CountOccurrences(pmr_src, "icb_mesh_tasks->GetVkBuffer()") == 0,
              "BO-25 PipelineMaterialRenderer 不得残留 icb_mesh_tasks 裸 GetVkBuffer");
        Check(CountOccurrences(pmr_src, "GetIndirectVkBuffer(") == 1,
              "BO-25 PipelineMaterialRenderer 必须有 1 处 GetIndirectVkBuffer 门控");
        Check(CountOccurrences(pmr_src, "icb_mesh_tasks_handle.IsValid()") == 2,
              "BO-25 PipelineMaterialRenderer 必须有 2 处句柄有效性守卫");

        // 25b：CPUCullReferenceSystem 跨系统借用必须经 MapDeviceBuffer/UnmapDeviceBuffer
        AnsiString cpu_src;
        if (!ReadSource(OS_TEXT("src/ecs/support/cull/CPUCullReferenceSystem.cpp"), cpu_src))
        {
            Check(false, "BO-25 CPUCullReferenceSystem.cpp 必须可读");
            return;
        }
        Check(CountOccurrences(cpu_src, "MapDeviceBuffer(vi_handle") == 1,
              "BO-25 CPUCullReferenceSystem 必须有 1 处 MapDeviceBuffer 门控");
        Check(CountOccurrences(cpu_src, "UnmapDeviceBuffer(vi_handle") == 1,
              "BO-25 CPUCullReferenceSystem 必须有 1 处 UnmapDeviceBuffer 门控");
        Check(CountOccurrences(cpu_src, "GetVisibleIndicesBuffer()->Map(") == 0,
              "BO-25 CPUCullReferenceSystem 不得残留跨系统裸 Map");

        // 25c：MaterialBatch 句柄字段存在且 Clear 复位
        AnsiString mb_hdr;
        if (!ReadSource(OS_TEXT("inc/hgl/ecs/core/render/MaterialBatch.h"), mb_hdr))
        {
            Check(false, "BO-25 MaterialBatch.h 必须可读");
            return;
        }
        Check(SegmentContains(mb_hdr, "icb_mesh_tasks", "icb_count_buffer", "icb_mesh_tasks_handle"),
              "BO-25 MaterialBatch.h 必须声明 icb_mesh_tasks_handle");
        AnsiString mb_src;
        if (!ReadSource(OS_TEXT("src/ecs/core/render/MaterialBatch.cpp"), mb_src))
        {
            Check(false, "BO-25 MaterialBatch.cpp 必须可读");
            return;
        }
        Check(SegmentContains(mb_src, "icb_mesh_tasks", "gpu_driven_override", "icb_mesh_tasks_handle"),
              "BO-25 MaterialBatch::Clear 必须复位 icb_mesh_tasks_handle");

        // 25d：GPUCullSystem 赋值句柄
        AnsiString cull_src;
        if (!ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull_src))
        {
            Check(false, "BO-25 GPUCullSystem.cpp 必须可读");
            return;
        }
        Check(CountOccurrences(cull_src, "batch->icb_mesh_tasks_handle") == 1,
              "BO-25 GPUCullSystem 必须赋值 batch->icb_mesh_tasks_handle");
    }

    // ── BO-26：资产与几何消费者等价契约 ─────────────────────────────────────────
    void TestConsumerAssetContract()
    {
        // 26a：GeometryDataPrivateBuffer 自持自毁（destructor delete vab + DestroyIBO）
        AnsiString gd_src;
        if (!ReadSource(OS_TEXT("src/Scene/geo/VKGeometryData.cpp"), gd_src))
        {
            Check(false, "BO-26 VKGeometryData.cpp 必须可读");
            return;
        }
        Check(SegmentContains(gd_src,
                              "~GeometryDataPrivateBuffer()",
                              "IndexBuffer *CreateIndexBuffer",
                              "BufferLifecycleAccess::Destroy(vab)"),
              "BO-26 GeometryDataPrivateBuffer 析构必须 delete vab");
        Check(SegmentContains(gd_src,
                              "~GeometryDataPrivateBuffer()",
                              "IndexBuffer *CreateIndexBuffer",
                              "DestroyIBO()"),
              "BO-26 GeometryDataPrivateBuffer 析构必须调用 DestroyIBO");

        // 26b：GeometryDataPrivateBufferBM 已句柄化
        Check(SegmentContains(gd_src,
                              "class GeometryDataPrivateBufferBM",
                              "class GeometryDataPool",
                              "ibo_handle"),
              "BO-26 GeometryDataPrivateBufferBM 必须持有 ibo_handle");

        // 26c：GeometryBufferPool 双路径析构（allocator 归还 / device SAFE_CLEAR）
        AnsiString pool_src;
        if (!ReadSource(OS_TEXT("src/Scene/geo/GeometryBufferPool.cpp"), pool_src))
        {
            Check(false, "BO-26 GeometryBufferPool.cpp 必须可读");
            return;
        }
        Check(SegmentContains(pool_src,
                              "GeometryBufferPool::~GeometryBufferPool()",
                              "GeometryBufferPool destroyed.",
                              "ReleaseAllocatorIndexBuffer(ibo_handle)"),
              "BO-26 GeometryBufferPool 析构 allocator 路径必须归还 IBO 句柄");
        Check(SegmentContains(pool_src,
                              "GeometryBufferPool::~GeometryBufferPool()",
                              "GeometryBufferPool destroyed.",
                              "BufferLifecycleAccess::Destroy(ibo)"),
              "BO-26 GeometryBufferPool 析构 device 路径必须经内部访问器销毁 ibo");

        // 26d：GeometryLoader staging 任务级瞬态（finalize 时 delete）
        AnsiString gl_src;
        if (!ReadSource(OS_TEXT("src/Scene/geo/GeometryLoader.cpp"), gl_src))
        {
            Check(false, "BO-26 GeometryLoader.cpp 必须可读");
            return;
        }
        Check(SegmentContains(gl_src,
                              "FinalizeStagedGeometryJob",
                              "on_complete",
                              "BufferLifecycleAccess::Destroy(job->staging)"),
              "BO-26 GeometryLoader finalize 必须 delete staging");

        // 26e：BufferView::GetWindowData 已含生死判定（liveness 门控）
        AnsiString bv_hdr;
        if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/BufferView.h"), bv_hdr))
        {
            Check(false, "BO-26 BufferView.h 必须可读");
            return;
        }
        Check(SegmentContains(bv_hdr,
                              "GetWindowData()",
                              "HasWindow()",
                              "AccessAllowed()"),
              "BO-26 GetWindowData 必须经 AccessAllowed 生死门控");
    }

    // ── BO-27：残留裸指针审计（等价契约封闭集）─────────────────────────────────
    void TestConsumerAuditResiduals()
    {
        // 27a：ContextGPU 仅 1 处 GetVkDeviceBuffer（l2w init-time BDA）
        AnsiString ctx_src;
        if (!ReadSource(OS_TEXT("src/ecs/render/vulkan/ContextGPU.cpp"), ctx_src))
        {
            Check(false, "BO-27 ContextGPU.cpp 必须可读");
            return;
        }
        Check(CountOccurrences(ctx_src, "GetVkDeviceBuffer()") == 1,
              "BO-27 ContextGPU 仅允许 1 处 init-time BDA");
        Check(CountOccurrences(ctx_src, "GetWindowData") == 0,
              "BO-27 ContextGPU 零 GetWindowData");

        // 27b：LineRenderPipeline 仅 1 处 GetVkBuffer（注册期 BDA）
        AnsiString line_src;
        if (!ReadSource(OS_TEXT("src/ecs/support/line/LineRenderPipeline.cpp"), line_src))
        {
            Check(false, "BO-27 LineRenderPipeline.cpp 必须可读");
            return;
        }
        Check(CountOccurrences(line_src, "GetVkBuffer()") == 1,
              "BO-27 LineRenderPipeline 仅允许 1 处注册期 BDA");

        // 27c：SimpleLineRenderPipeline 仅 1 处 GetVkBuffer
        AnsiString sline_src;
        if (!ReadSource(OS_TEXT("src/ecs/support/line/SimpleLineRenderPipeline.cpp"), sline_src))
        {
            Check(false, "BO-27 SimpleLineRenderPipeline.cpp 必须可读");
            return;
        }
        Check(CountOccurrences(sline_src, "GetVkBuffer()") == 1,
              "BO-27 SimpleLineRenderPipeline 仅允许 1 处注册期 BDA");

        // 27d：GPUCullSystem DeclareShadowBuffer 间接路径已经句柄门控
        AnsiString cull_src;
        if (!ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull_src))
        {
            Check(false, "BO-27 GPUCullSystem.cpp 必须可读");
            return;
        }
        Check(CountOccurrences(cull_src, "GetIndirectVkBuffer(indirect_commands_handle_)") >= 1,
              "BO-27 DeclareShadowBuffer 间接路径必须经 GetIndirectVkBuffer 门控");
        Check(CountOccurrences(cull_src, "GetWindowData") == 0,
              "BO-27 GPUCullSystem 零 GetWindowData");
    }

    // ── BO-28：退休唯一路径契约（跨家族、关闭阻塞、恰好一次）───────────────────
    void TestDecoupleRetirementContract()
    {
        AnsiString bm_src;
        if (!ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(false, "BO-28 BufferManager.cpp 必须可读");
            return;
        }

        // 28a：三家族 Retire 均经统一凭据入口；退休环调用收敛到唯一执行器。
        Check(CountOccurrences(bm_src, "RetireWithCredential(") == 4,
              "BO-28 IBO/VertexAttribBuffer/Buffer 三家族必须共用同一凭据退休入口");
        Check(CountOccurrences(bm_src, "buffer_retire_ring->RetireDetailed(") == 2,
              "BO-28 退休环调用只允许唯一执行器与未登记兼容路径");

        // 28b：Release(BufferOwner*) 有效句柄走统一受理（不再直达退休环）
        Check(SegmentContains(bm_src,
                              "BufferReleaseStatus BufferManager::Release(::hgl::render::vulkan::BufferOwner *buf)",
                              "}//namespace",
                              "RequestBufferRetirement("),
              "BO-28 Release 必须经统一受理");

        // 28c：无句柄缓冲必须拒绝（rm_buffers 已移除）
        Check(SegmentContains(bm_src,
                              "BufferReleaseStatus BufferManager::Release(::hgl::render::vulkan::BufferOwner *buf)",
                              "}//namespace",
                              "载荷没有托管句柄"),
              "BO-28 无句柄缓冲必须拒绝而非走旧路径");

        // 28d：创建失败回滚 delete 仅在 !handle.IsValid() 守卫内
        Check(CountOccurrences(bm_src, "if (!handle.IsValid())") >= 2,
              "BO-28 创建失败回滚必须有 IsValid 守卫");

        // 28e：静默退休只在唯一执行器与未登记兼容路径出现
        Check(CountOccurrences(bm_src, "RetireQuiesced(") >= 2,
              "BO-28 静默退休必须收敛到执行器/兼容路径");
    }

    // ── BO-29：工厂唯一所有权契约（rm_buffers 已移除、登记事务完整）─────────
    void TestDecoupleFactoriesContract()
    {
        AnsiString bm_h, bm_src;
        if (!ReadSource(OS_TEXT("inc/hgl/scene/module/BufferManager.h"), bm_h))
        { Check(false, "BO-29 BufferManager.h 必须可读"); return; }
        if (!ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        { Check(false, "BO-29 BufferManager.cpp 必须可读"); return; }

        // 29a：rm_buffers 彻底移除
        Check(CountOccurrences(bm_h, "rm_buffers") == 0,
              "BO-29 BufferManager.h 不得残留 rm_buffers");
        Check(CountOccurrences(bm_src, "rm_buffers") == 0,
              "BO-29 BufferManager.cpp 不得残留 rm_buffers");

        // 29b：AddBuffer / ClearAllBuffers 已删除
        Check(CountOccurrences(bm_h, "AddBuffer") == 0,
              "BO-29 AddBuffer 必须已删除");
        Check(CountOccurrences(bm_h, "ClearAllBuffers") == 0,
              "BO-29 ClearAllBuffers 必须已删除");

        // 29c：所有 BM 工厂仍经发布前登记（唯一所有权 + 生命周期记录）
        Check(CountOccurrences(bm_src, "CommitManagedRegistration(") >= 5,
              "BO-29 IBO/VertexAttribBuffer/UBO/SSBO/INBO 工厂均经 CommitManagedRegistration");

        // 29d：两阶段事务预留仍存在
        Check(CountOccurrences(bm_src, "ReserveSlotCapacityForRegistration()") >= 2,
              "BO-29 CreateVertexAttribBuffer/CreateIndexBuffer 必须有容量预留");

        // 29e：Release 无句柄时拒绝（不走旧路径）
        Check(SegmentContains(bm_src, "BufferReleaseStatus BufferManager::Release(::hgl::render::vulkan::BufferOwner *buf)",
                              "}//namespace", "载荷没有托管句柄"),
              "BO-29 Release 无句柄必须拒绝");
    }

    // ── 30. 访问契约重新验收（rh4-decouple-access）─────────────────────────
    void TestDecoupleAccessContract()
    {
        // 30a：LivenessMatches 必须同时核验代际与身份（不得只看令牌锁得住）
        AnsiString ba;
        if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/BufferAccess.h"), ba))
        {
            Check(false, "BO-30 BufferAccess.h 必须可读");
            return;
        }
        Check(SegmentContains(ba, "inline bool LivenessMatches(",
                              "}//namespace vk_detail", "handle.Generation() != version"),
              "BO-30 LivenessMatches 必须比较句柄代际与捕获版本");
        Check(SegmentContains(ba, "inline bool LivenessMatches(",
                              "}//namespace vk_detail", "alive->owner_id == owner_id && alive->generation == version"),
              "BO-30 LivenessMatches 必须同时核验 owner_id 与 generation");

        // 30b：RawDataAccess 继承 BufferViewProof，全部入口 AccessAllowed() 守卫
        AnsiString tav;
        if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/TypedArrayView.h"), tav))
        {
            Check(false, "BO-30 TypedArrayView.h 必须可读");
            return;
        }
        Check(strstr(tav.c_str(), "class RawDataAccess : public BufferViewProof") != nullptr,
              "BO-30 RawDataAccess 必须继承 BufferViewProof");
        Check(CountOccurrences(tav, "AccessAllowed()") >= 10,
              "BO-30 RawDataAccess 各入口必须经 AccessAllowed() 守卫");

        // 30c：外层 Write/Seek/Begin 必须有 IsOwnerAlive() 门（覆盖 VertexAttribDataAccess 路径）
        Check(SegmentContains(tav, "bool Write(const T& value)",
                              "bool Seek(size_t offset)", "!data_access || !IsOwnerAlive()"),
              "BO-30 外层 Write 必须复核数据源存活");
        Check(SegmentContains(tav, "bool Seek(size_t offset)",
                              "void Begin()", "!data_access || !IsOwnerAlive()"),
              "BO-30 外层 Seek 必须复核数据源存活");
        Check(SegmentContains(tav, "void Begin()",
                              "};", "data_access && IsOwnerAlive()"),
              "BO-30 外层 Begin 必须复核数据源存活");

        // 30d：StampProof 使用 if constexpr 自动为 BufferViewProof 派生类盖证
        Check(strstr(tav.c_str(), "if constexpr(std::is_base_of_v<BufferViewProof, DataAccessType>)") != nullptr,
              "BO-30 StampProof 必须用 if constexpr 识别 BufferViewProof 派生");

        // 30e：生产地址工厂必须经借用路径（不得裸 peek）
        AnsiString bm_src;
        if (!ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(false, "BO-30 BufferManager.cpp 必须可读");
            return;
        }
        Check(SegmentContains(bm_src, "BufferAddress BufferManager::GetDeviceBufferAddress(",
                              "MappedWindow BufferManager::MapDeviceBuffer(", "BorrowDeviceBuffer("),
              "BO-30 GetDeviceBufferAddress 必须经借用路径");
        Check(SegmentContains(bm_src, "MappedWindow BufferManager::MapDeviceBuffer(",
                              "BufferAddress BufferManager::GetDeviceBufferAddressAligned16(", "BorrowDeviceBuffer("),
              "BO-30 MapDeviceBuffer 必须经借用路径");
    }

    // ── 31. Buffer 最终集成门禁：全范围无租约窥探归零 + 自持家族拆解次序 ──
    void TestBufferRefsIntegrationContract()
    {
        // 31a：一整轮「登记 → 借用 → 归还 → 释放」不得产生任何无租约窥探。
        //      这是 access 阶段遗留的运行时判据：GetUnleasedPeekCount() 必须为 0。
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 31), "BO-31 域登记必须成功");

        int destroyed = 0;
        FakeBuffer *ibo = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle handle = Register(map, ibo);
        Check(handle.IsValid(), "BO-31 登记必须成功");

        {
            BufferBorrow borrow = BorrowIndexOnly(map, handle);
            Check(bool(borrow) && borrow.Get() == ibo, "BO-31 带租约借用必须拿到同一载荷");
        }
        Check(map.GetStats().borrowed_count == 0u, "BO-31 借用析构后租约必须归零");
        Check(map.GetUnleasedPeekCount() == 0ull, "BO-31 租约路径不得累加无租约窥探计数");

        // 31b：计数器本身必须是活的——否则 31a 的 0 只是「没人统计」的假绿。
        Check(map.PeekForDiagnostics(handle) == ibo, "BO-31 诊断窥探仍须能看见活载荷");
        Check(map.GetUnleasedPeekCount() == 1ull, "BO-31 每次诊断窥探都必须被计数（判据非空转）");
        Check(map.GetStats().borrowed_count == 0u, "BO-31 诊断窥探不得留下租约");

        BufferOwner *handed_over = nullptr;
        Check(map.ReleaseSlot(handle, handed_over) == BufferSlotMap::ReleaseResult::Released,
              "BO-31 无租约残留时释放必须即时交出载荷");
        BufferLifecycleAccess::Destroy(handed_over);
        Check(destroyed == 1, "BO-31 载荷必须恰好销毁一次");

        // 31c：buffer 路径上唯一的无租约生产入口必须已被删除（结构性归零，
        //      而不是「碰巧没人调用」）。取 IBO 只剩带租约的 BorrowIBO。
        AnsiString bmh, bm_src;
        if (!ReadSource(OS_TEXT("inc/hgl/scene/module/BufferManager.h"), bmh) ||
            !ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(false, "BO-31 BufferManager 头/源必须可读");
            return;
        }
        Check(CountOccurrences(bmh, "IndexBuffer *ResolveIBO(") == 0,
              "BO-31 BufferManager.h 不得再声明无租约 ResolveIBO");
        Check(CountOccurrences(bm_src, "PeekForDiagnostics") <= 2,
              "BO-31 无租约窥探只允许在统一权威做类型/存活复核（不得扩散到业务入口）");
        Check(CountOccurrences(bm_src, "BufferBorrow BufferManager::BorrowIBO(") == 1,
              "BO-31 带租约的 BorrowIBO 必须仍在（替代入口）");

        // 31d：自持（系统生命周期）家族的拆解次序——视图必须先于缓冲销毁，
        //      否则视图 Unmap 会摸到已释放的缓冲。
        AnsiString wgr;
        if (!ReadSource(OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"), wgr))
        {
            Check(false, "BO-31 WorldGPUResources.cpp 必须可读");
            return;
        }
        Check(SegmentContains(wgr, "void WorldGPUResources::Release(",
                              "void WorldGPUResources::UploadEntityGPUDirtyRows(",
                              "bm->ReleaseByHandle(world_addresses_buffer->GetHandle()"),
              "BO-31 WorldGPUResources 必须经 BufferManager 释放自持缓冲");
        Check(CountOccurrences(wgr, "GetWindowData") == 0,
              "BO-31 WorldGPUResources 不得裸取映射窗口指针");

        AnsiString trp;
        if (!ReadSource(OS_TEXT("src/ecs/support/text/TextRenderPipeline.cpp"), trp))
        {
            Check(false, "BO-31 TextRenderPipeline.cpp 必须可读");
            return;
        }
        Check(SegmentContains(trp, "bool TextRenderPipeline::TeardownResources",
                              "const AnsiString TextRenderPipeline::kName",
                              "res.generation = TextGPUGeneration{};")
              && SegmentContains(trp, "bool TextRenderPipeline::TeardownResources",
                                 "const AnsiString TextRenderPipeline::kName",
                                 "range_pool_.Shutdown(proof_all)"),
              "BO-31 TextRenderPipeline 必须释放 Generation Range 后通过 RangePool 关闭/回收");
        Check(CountOccurrences(trp, "GetWindowData") == 0,
              "BO-31 TextRenderPipeline 不得裸取映射窗口指针");

        // 31e：长生命周期 BDA 缓存只能取自**自己持有**的缓冲（注册期缓存等价契约）。
        AnsiString arp, sbr, btm;
        if (!ReadSource(OS_TEXT("src/Render/Vulkan/buffer/ActiveRowPool.cpp"), arp) ||
            !ReadSource(OS_TEXT("src/Scene/module/SSBOBufferRegistry.cpp"), sbr) ||
            !ReadSource(OS_TEXT("src/Render/Vulkan/VKBindlessTextureManager.cpp"), btm))
        {
            Check(false, "BO-31 自持 BDA 家族源码必须可读");
            return;
        }
        Check(CountOccurrences(arp, "GetBufferDeviceAddress(new_buffer->GetBuffer())") == 1,
              "BO-31 ActiveRowPool 的设备地址必须取自自持缓冲");
        Check(CountOccurrences(sbr, "GetBufferDeviceAddress(null_row_buffer->GetBuffer())") == 1,
              "BO-31 SSBOBufferRegistry 空行地址必须取自自持缓冲");
        Check(CountOccurrences(btm, "desc_buffer_address_ = vkGetBufferDeviceAddress(device_, &addr_info)") == 1
                  && CountOccurrences(btm, "address=vkGetBufferDeviceAddress(device_,&addr)") == 1,
              "BO-31 Bindless 描述缓冲地址必须取自自持缓冲");
    }

    // ── BO-32：主 Draw 的 ICB 读用途登记契约（rh6-main-draw r1 拆层）──────────────
    // 运行时行为由真机用例 TestMainDrawUsesGPU 覆盖；这里钉的是**结构**：
    // 两层入口（身份 / 句柄）职责不重叠、委托唯一、生产下发点消费登记结果，
    // 防止后续改动把「身份 → 用途」这段又内联回批处理路径而重新出现两套语义。
    void TestIndirectDrawUseContract()
    {
        AnsiString hdr, src;
        if (!ReadSource(OS_TEXT("inc/hgl/ecs/support/pipeline/PipelineMaterialRenderer.h"), hdr) ||
            !ReadSource(OS_TEXT("src/ecs/support/pipeline/PipelineMaterialRenderer.cpp"), src))
        {
            Check(false, "BO-32 PipelineMaterialRenderer 头/源必须可读");
            return;
        }

        // 32a：头文件只暴露两个入口，且都不再向外吐租约（裸 BufferBorrow 出参已归零）。
        Check(CountOccurrences(hdr, "static ::hgl::render::vulkan::FrameDiag RecordIndirectDrawUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,") == 2,
              "BO-32 必须声明句柄入口与身份入口两个登记函数");
        Check(CountOccurrences(hdr, "scene::BufferManager *buffer_manager,") == 1,
              "BO-32 句柄入口必须经 BufferManager 借用");
        Check(CountOccurrences(hdr, "const ::hgl::render::vulkan::BufferOwner *icb_owner);") == 1,
              "BO-32 身份入口必须以 BufferOwner 取身份");
        Check(CountOccurrences(hdr, "BufferBorrow *out_borrow") == 0,
              "BO-32 不得回潮向外泄漏租约出参");

        // 32b：实现侧两个定义 + 唯一委托点（三层只负责「句柄 → 借用 → 委托」）。
        Check(CountOccurrences(src, "::hgl::render::vulkan::FrameDiag PipelineMaterialRenderer::RecordIndirectDrawUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,") == 2,
              "BO-32 两个入口都必须有定义");
        Check(CountOccurrences(src, "return RecordIndirectDrawUse(cmd, borrow.Get());") == 1,
              "BO-32 句柄入口必须委托身份入口（不得存在两套登记语义）");

        // 32c：借用失败如实返回 Invalid，绝不降级成「静默不登记」。
        Check(SegmentContains(src, "scene::BufferManager *buffer_manager,",
                              "return RecordIndirectDrawUse(cmd, borrow.Get());",
                              "\"indirect-draw-icb-borrow-failed\""),
              "BO-32 借用失败必须点名 indirect-draw-icb-borrow-failed");
        // 32d：参数校验次序——先 cmd 再 buffer_manager（三层与两层的失败口径一致）。
        Check(SegmentContains(src, "::hgl::render::vulkan::FrameDiag PipelineMaterialRenderer::RecordIndirectDrawUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,",
                              "\"indirect-draw-buffer-manager-null\"",
                              "\"indirect-draw-cmd-null\""),
              "BO-32 句柄入口必须先验 cmd 再验 buffer_manager");

        // 32e：身份入口——先验 owner，再按集合状态拒绝，reason 取状态名（不猜、不静默接受）。
        Check(SegmentContains(src, "const ::hgl::render::vulkan::BufferOwner *icb_owner)",
                              "void PipelineMaterialRenderer::ProcIndirectRender(",
                              "\"indirect-draw-icb-owner-null\""),
              "BO-32 身份入口必须点名 indirect-draw-icb-owner-null");
        Check(CountOccurrences(src,"return RecordDrawReadUse(cmd,icb_owner);")==1
              && SegmentContains(src, "::hgl::render::vulkan::FrameDiag RecordDrawReadUse(",
                                 "PipelineMaterialRenderer::PipelineMaterialRenderer(",
                                 "uses.GetState()!=::hgl::render::vulkan::ResourceUseSetState::Recording"),
              "BO-32 身份入口必须委托共用 Recording 状态门");
        Check(SegmentContains(src, "::hgl::render::vulkan::FrameDiag RecordDrawReadUse(",
                              "PipelineMaterialRenderer::PipelineMaterialRenderer(",
                              "::hgl::render::vulkan::ResourceUseSetStateName(uses.GetState())"),
              "BO-32 状态门拒绝的 reason 必须是当前状态名");

        // 两个身份入口共用同一读用途覆盖判定，不在批次/流路径各自申请用途。
        Check(CountOccurrences(src, "::hgl::render::vulkan::ResourceUseSet &uses=cmd->GetUseSet();") == 1,
              "BO-32 两个身份入口共用一个用途集合判定");
        Check(CountOccurrences(src, "cmd->RecordResourceUse(key,::hgl::render::vulkan::ResourceUsage::Read,lease)") == 1,
              "BO-32 共用身份→用途登记必须只有一处，且口径为 Read");
        Check(CountOccurrences(src, "cmd->GetUseSet().RecordUse") == 0,
              "BO-32 不得绕过 RecordResourceUse 裸写用途集合");

        // 32g：生产下发点必须真的消费登记结果（失败即放弃该命令）。
        Check(CountOccurrences(src, "const ::hgl::render::vulkan::FrameDiag use_diag = RecordIndirectDrawUse(cmd_buf,") == 1,
              "BO-32 批处理下发点必须经统一入口登记");
        Check(CountOccurrences(src, "if (false == use_diag.Ok())") == 1,
              "BO-32 登记失败必须被消费");
        Check(SegmentContains(src, "if (false == use_diag.Ok())",
                              "cmd_buf->DrawMeshTasksIndirect(",
                              "return;"),
              "BO-32 登记失败必须放弃该命令（身份已闭入时继续绘制即 use-after-free）");
    }

    // ── BO-33：compute（cull）用途登记与提交收敛契约（rh6-compute）──────────────
    // 运行时行为由真机用例 TestComputeUsesGPU 覆盖（真实 ComputeCmdBuffer + 真实
    // 提交 + 完成证明 + 收敛 + 读回）。这里钉的是**结构**：统一 helper 是唯一入口、
    // 三处 dispatch 都经它登记、提交凭据被保存并在两条复用路径上收敛、失败路径走
    // 丢弃协议。BufferManager 构造受 GraphModuleManager 友元限制，句柄借取分支
    // 无法在台架构造，只能在此钉源码。
    void TestComputeUseContract()
    {
        AnsiString hdr, src, cull;
        if (!ReadSource(OS_TEXT("inc/hgl/ecs/support/cull/CullComputeUse.h"), hdr) ||
            !ReadSource(OS_TEXT("src/ecs/support/cull/CullComputeUse.cpp"), src) ||
            !ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull))
        {
            Check(false, "BO-33 CullComputeUse 头/源与 GPUCullSystem 源必须可读");
            return;
        }

        // 33a：两个登记入口（身份 / 句柄）+ 一个收敛入口，不多不少。
        Check(CountOccurrences(hdr, "::hgl::render::vulkan::FrameDiag RecordComputeUse(::hgl::render::vulkan::CommandBuffer *cmd,") == 2,
              "BO-33 必须声明身份入口与句柄入口两个登记函数");
        Check(CountOccurrences(hdr, "::hgl::render::vulkan::FrameDiag SettleComputeSubmission(::hgl::render::vulkan::CommandBuffer *cmd,") == 1,
              "BO-33 必须声明唯一的提交收敛入口");
        Check(CountOccurrences(src, "return cmd->RecordDispatchUse(owner->GetResourceIdentity(),usage);") == 1,
              "BO-33 身份→用途登记必须只有一处（compute 走 RecordDispatchUse）");
        Check(CountOccurrences(src, "const ::hgl::render::vulkan::FrameDiag diag=RecordComputeUse(cmd,borrow.Get(),usage);") == 1,
              "BO-33 类型化句柄入口必须委托身份入口（不得存在两套登记语义）");
        Check(CountOccurrences(src, "buffer_manager->BorrowIndirectBuffer(handle)") == 1
              && CountOccurrences(src, "buffer_manager->BorrowDeviceBuffer(handle)") == 1,
              "BO-33 句柄解析必须按显式 General/Indirect 类型经 BufferManager 借用");
        Check(CountOccurrences(src, "NoteUseFailure(site,reason,required,") == 1,
              "BO-33 类型化登记失败必须按必需/可选回灌诊断");

        // 33b：参数门口径与次序——空句柄是正常形态（可选 Ok 静默跳过），且先于 manager 判空。
        // 入口为：缓冲·owner / 类型化句柄内部 helper / 纹理；各自点名 cmd-null。
        Check(CountOccurrences(src, "\"compute-use-cmd-null\"") == 3,
              "BO-33 三个登记入口都必须点名 compute-use-cmd-null");
        Check(CountOccurrences(src, "\"compute-use-owner-null\"") == 1,
              "BO-33 身份入口必须点名 compute-use-owner-null");
        Check(SegmentContains(src, "const BufferHandle &handle,",
                              "const ::hgl::render::vulkan::FrameDiag diag=RecordComputeUse(cmd,borrow.Get(),usage);",
                              "\"compute-use-handle-empty\""),
              "BO-33 可选空句柄必须静默跳过并点名 compute-use-handle-empty");
        Check(SegmentContains(src, "\"compute-use-handle-empty\"",
                              "const ::hgl::render::vulkan::FrameDiag diag=RecordComputeUse(cmd,borrow.Get(),usage);",
                              "\"compute-use-buffer-manager-null\""),
              "BO-33 空句柄门必须先于 buffer_manager 判空");
        Check(SegmentContains(src, "\"compute-use-handle-empty\"",
                              "const ::hgl::render::vulkan::FrameDiag diag=RecordComputeUse(cmd,borrow.Get(),usage);",
                              "\"compute-use-buffer-kind-mismatch\""),
              "BO-33 借用失败必须区分类型不匹配与 compute-use-buffer-borrow-failed");
        Check(CountOccurrences(src, "\"compute-use-required-missing\"") == 2
              && CountOccurrences(src, "\"compute-use-buffer-kind-mismatch\"") == 1,
              "BO-33 必需空句柄与类型不匹配必须有独立诊断");

        // 33c：收敛入口的拒绝口径齐备，且身份门先于完成查询（不得跨队列比序号）。
        Check(CountOccurrences(src, "\"settle-cmd-null\"") == 1, "BO-33 收敛必须点名 settle-cmd-null");
        Check(CountOccurrences(src, "\"settle-queue-null\"") == 1, "BO-33 收敛必须点名 settle-queue-null");
        Check(CountOccurrences(src, "\"settle-token-missing\"") == 1,
              "BO-33 凭据缺失但有活跃用途必须点名 settle-token-missing");
        Check(CountOccurrences(src, "\"settle-nothing\"") == 1,
              "BO-33 无凭据无用途必须幂等返回 settle-nothing");
        Check(CountOccurrences(src, "\"settle-unknown-submission\"") == 1,
              "BO-33 身份不符必须点名 settle-unknown-submission");
        Check(SegmentContains(src, "\"settle-unknown-submission\"",
                              "const ::hgl::render::vulkan::FrameDiag diag = use_set.ReportCompletion(",
                              "const ::hgl::render::vulkan::DeviceQueueCompletionOracle oracle(queue);"),
              "BO-33 身份门必须先于完成查询");
        Check(CountOccurrences(src, "completion = oracle.Query(token);") == 2,
              "BO-33 等待前后都须经统一判定器，支持历史完成记录回收");
        Check(CountOccurrences(src, "\"settle-proof-unavailable\"") == 1,
              "BO-33 证据不可用必须区别于在飞或等待超时");
        Check(SegmentContains(src, "if(token.queue_instance!=queue->GetInstanceId()",
                              "\"settle-unknown-submission\"",
                              "token.device_generation!=queue->GetDeviceGeneration()"),
              "BO-33 身份门必须同时核验队列实例与设备代际");
        Check(CountOccurrences(src, "wait_for_completion?\"settle-wait-failed\":\"settle-in-flight\"") == 1,
              "BO-33 未证明完成必须按等待模式区分 settle-wait-failed / settle-in-flight");
        Check(CountOccurrences(src, "token = ::hgl::render::vulkan::GpuSubmissionToken{};") == 1,
              "BO-33 收敛成功必须恰好一处作废凭据（拒绝路径不得作废）");

        // 33d：R1-F 生产侧统一登记函数返回 bool，必需用途走 Require* 并在任何 GPU 命令前
        // 消费失败；Indirect 命令表必须走显式 Indirect 类型入口；HZB 归约循环前一次登记读+写。
        Check(CountOccurrences(cull, "bool GPUCullSystem::RecordCullDispatchUses(::hgl::render::vulkan::CommandBuffer *cmd)") == 1,
              "BO-33 cull 必须有唯一的统一登记函数定义");
        Check(CountOccurrences(cull, "if(!RecordCullDispatchUses(cmd))") == 2,
              "BO-33 主 cull 与 shadow cull 两处 dispatch 都必须经统一登记函数并消费结果");
        Check(SegmentContains(cull, "bool GPUCullSystem::RecordCullDispatchUses(::hgl::render::vulkan::CommandBuffer *cmd)",
                              "bool GPUCullSystem::RecordInlineMainCull(",
                              "if (!cmd || !buffer_manager_)"),
              "BO-33 统一登记函数必须先过 cmd / buffer_manager 门");
        Check(SegmentContains(cull, "bool GPUCullSystem::RecordCullDispatchUses(::hgl::render::vulkan::CommandBuffer *cmd)",
                              "bool GPUCullSystem::RecordInlineMainCull(",
                              "return RequireComputeUse(cmd,buffer_manager_,handle,usage).Ok();"),
              "BO-33 已启用必需用途必须经 RequireComputeUse 并消费结果");
        Check(CountOccurrences(cull, "RequireComputeIndirectUse(cmd,buffer_manager_,indirect_commands_handle_,::hgl::render::vulkan::ResourceUsage::Write)") == 1,
              "BO-33 IndirectCommands 必须经显式 Indirect 类型必需入口登记");
        Check(CountOccurrences(cull, "RecordComputeUse(cmd,buffer_manager_,") == 1,
              "BO-33 普通可选句柄入口只保留 optional 分支一处");
        Check(CountOccurrences(cull, "hzb_depth_handle_,::hgl::render::vulkan::ResourceUsage::Write)") == 1,
              "BO-33 HZB 归约必须在循环前登记一次写用途");
        Check(CountOccurrences(cull, "hzb_depth_handle_,::hgl::render::vulkan::ResourceUsage::Read)") == 1,
              "BO-33 HZB 归约必须在循环前登记一次读用途");
        Check(SegmentContains(cull, "if(!RequireComputeUse(cmd,buffer_manager_,hzb_depth_handle_,::hgl::render::vulkan::ResourceUsage::Write).Ok()",
                              "for (uint32_t mip = 0; mip < hzb_mip_count_; ++mip)",
                              "hzb_depth_handle_,::hgl::render::vulkan::ResourceUsage::Read).Ok()"),
              "BO-33 HZB 读写登记都必须先于首个归约 dispatch");
        Check(SegmentContains(cull, "if (!RequireComputeUse(cmd, buffer_manager_, model_batch_decision_handle_, ::hgl::render::vulkan::ResourceUsage::Write).Ok()",
                              "cmd->BindPipeline(model_batch_classify_pipeline_);",
                              "InvalidateModelBatchPassExtensions(pass);"),
              "BO-33 ModelBatch 输出/输入登记失败必须使该 pass 失效");

        // 33e：提交凭据必须被保存，且两条槽位复用路径都按精确 token 收敛。
        Check(CountOccurrences(cull, "cull_submit_tokens_[batch_slot]=cull_token;") == 1,
              "BO-33 提交成功必须保存凭据（不得丢在局部变量里）");
        Check(CountOccurrences(cull, "SettleComputeSubmission(cull_cmds_[") == 2,
              "BO-33 关闭与槽位复用两条路径都必须收敛提交");
        Check(SegmentContains(cull, "if (!cull_cmd_submitted_[i])",
                              "SAFE_CLEAR(cull_queue_);",
                              "true);"),
              "BO-33 关闭路径必须阻塞等待完成证明");
        Check(SegmentContains(cull, "bool GPUCullSystem::WaitForCullSlot(uint32_t slot)",
                              "cull_cmd_submitted_[slot] = false;",
                              "true);"),
              "BO-33 槽位复用必须阻塞等待该命令的精确提交凭据");
        Check(!SegmentContains(cull, "bool GPUCullSystem::WaitForCullSlot(uint32_t slot)",
                               "cull_cmd_submitted_[slot] = false;",
                               "WaitFenceAt("),
              "BO-33 槽位复用不得以 fence 槽替代命令的提交凭据");
        Check(CountOccurrences(cull, "cull_submit_tokens_[i] = ::hgl::render::vulkan::GpuSubmissionToken{};") == 1,
              "BO-33 关闭收尾必须清零全部槽位凭据");
        Check(CountOccurrences(cull, "cull_submit_tokens_[batch_slot] = ::hgl::render::vulkan::GpuSubmissionToken{};") == 2,
              "BO-33 确定未提交/未知冻结都必须以无效凭据阻止槽位复用");

        // 33g：R1-G 录制期 CPU 状态只能按真实提交事实收敛。
        Check(SegmentContains(cull, "void GPUCullSystem::NotifyMainCullSubmitStatus(",
                              "bool GPUCullSystem::BindModelBatchGpuOutput(",
                              "if (status == ::hgl::render::vulkan::SyncSubmitStatus::Failed || status == ::hgl::render::vulkan::SyncSubmitStatus::Unknown)")
              && SegmentContains(cull, "void GPUCullSystem::NotifyMainCullSubmitStatus(",
                              "bool GPUCullSystem::BindModelBatchGpuOutput(",
                              "cluster_lod_.CommitSubmission(status);")
              && SegmentContains(cull, "void GPUCullSystem::NotifyMainCullSubmitStatus(",
                              "bool GPUCullSystem::BindModelBatchGpuOutput(",
                              "if (model_batch_history_backup_valid_)"),
              "BO-33 主 cull 三态回调必须提交/撤销历史并冻结未知");
        Check(CountOccurrences(cull, "custom_data_out_seed_pending_ = true;") == 2
              && CountOccurrences(cull, "bone_offset_out_seed_pending_ = true;") == 2,
              "BO-33 主/阴影一次性种子录制期只记 pending");
        Check(CountOccurrences(cull, "cull_queue_->SubmitDetailed(cmd, nullptr, 0, nullptr, 0)") == 1
              && SegmentContains(cull, "const ::hgl::render::vulkan::SubmitResult submit_result =",
                                 "cull_cmd_fence_slots_[batch_slot]=submit_fence_slot;",
                                 "if(submit_result.IsDeterministicNotSubmitted())"),
              "BO-33 阴影提交必须区分确定未提交与未知/失败");
        Check(SegmentContains(cull, "if (!custom_data_out_seeded_ && !custom_data_out_seed_pending_ && custom_data_out_buffer_)",
                              "if (!bone_offset_out_seeded_ && !bone_offset_out_seed_pending_ && bone_offset_out_buffer_)",
                              "custom_data_out_seed_pending_ = true;"),
              "BO-33 种子重录必须防止重复充填并在提交后提交标记");

        // 33f：End / Submit 失败必须走丢弃协议并点名原因（不留悬挂用途）。
        Check(CountOccurrences(cull, "cmd->RequestUseDiscard(\"cull-end-failed\");") == 1,
              "BO-33 End 失败必须请求丢弃用途");
        Check(CountOccurrences(cull, "cmd->ConfirmUseDiscard(\"cull-end-failed\");") == 1,
              "BO-33 End 失败必须确认丢弃用途");
        Check(CountOccurrences(cull, "cmd->RequestUseDiscard(\"cull-submit-failed\");") == 1,
              "BO-33 Submit 失败必须请求丢弃用途");
        Check(CountOccurrences(cull, "cmd->ConfirmUseDiscard(\"cull-submit-failed\");") == 1,
              "BO-33 Submit 失败必须确认丢弃用途");
    }

    // ── BO-34：模型间接绘制的数据缓冲读用途登记契约（rh6-model-indirect）────────
    // 运行时行为由真机用例 TestModelIndirectUsesGPU 覆盖（真实 RenderCmdBuffer + 真实
    // 提交 + 完成证明 + 收敛 + GPU 读回）。这里钉的是**结构**：单缓冲入口是唯一登记点、
    // 批级聚合覆盖四类数据且空指针跳过不计失败、生产下发点在 PushRootAddresses 之前
    // 消费登记结果且只告警一次。聚合入口的第四类（L2W 变换表）由 BufferManager 创建，
    // 台架取不到真实缓冲，其取值来源只能在此钉源码。
    void TestModelIndirectUseContract()
    {
        AnsiString hdr, src;
        if (!ReadSource(OS_TEXT("inc/hgl/ecs/support/pipeline/PipelineMaterialRenderer.h"), hdr) ||
            !ReadSource(OS_TEXT("src/ecs/support/pipeline/PipelineMaterialRenderer.cpp"), src))
        {
            Check(false, "BO-34 PipelineMaterialRenderer 头/源必须可读");
            return;
        }

        // 34a：两个入口（单缓冲身份 / 批级聚合）+ 每实例一次性告警闩，不多不少。
        Check(CountOccurrences(hdr, "static ::hgl::render::vulkan::FrameDiag RecordModelIndirectUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,") == 1,
              "BO-34 必须声明唯一的单缓冲身份入口");
        Check(CountOccurrences(hdr, "static ::hgl::render::vulkan::FrameDiag RecordModelIndirectUses(::hgl::render::vulkan::RenderCmdBuffer *cmd,") == 1,
              "BO-34 必须声明唯一的批级聚合入口");
        Check(CountOccurrences(hdr, "bool model_indirect_use_refused_logged_ = false;") == 1,
              "BO-34 必须有每实例一次性「模型数据用途被拒」告警闩");
        Check(CountOccurrences(hdr, "uint32_t *refused_count = nullptr);") == 1,
              "BO-34 聚合入口必须可回填被拒条数（默认参数不强制调用方接收）");

        // 34b：参数门口径与次序——先 cmd 再 owner；聚合先 cmd 再 batch。
        Check(CountOccurrences(src, "\"model-indirect-cmd-null\"") == 2,
              "BO-34 两个入口都必须点名 model-indirect-cmd-null");
        Check(CountOccurrences(src, "\"model-indirect-owner-null\"") == 1,
              "BO-34 单缓冲入口必须点名 model-indirect-owner-null");
        Check(CountOccurrences(src, "\"model-indirect-batch-null\"") == 1,
              "BO-34 聚合入口必须点名 model-indirect-batch-null");
        Check(SegmentContains(src, "PipelineMaterialRenderer::RecordModelIndirectUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,",
                              "PipelineMaterialRenderer::RecordModelIndirectUses(",
                              "\"model-indirect-owner-null\""),
              "BO-34 单缓冲入口必须先验 cmd 再验 owner");
        Check(SegmentContains(src, "PipelineMaterialRenderer::RecordModelIndirectUses(::hgl::render::vulkan::RenderCmdBuffer *cmd,",
                              "void PipelineMaterialRenderer::ProcIndirectRender(",
                              "\"model-indirect-batch-null\""),
              "BO-34 聚合入口必须先验 cmd 再验 batch");

        // 34c：共享状态门；同键 Write 覆盖只限相同资源身份与代际。
        Check(SegmentContains(src, "PipelineMaterialRenderer::RecordModelIndirectUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,",
                              "PipelineMaterialRenderer::RecordModelIndirectUses(",
                              "return RecordDrawReadUse(cmd,data_owner);"),
              "BO-34 单缓冲入口必须委托共享状态门");
        Check(SegmentContains(src, "::hgl::render::vulkan::FrameDiag RecordDrawReadUse(",
                              "PipelineMaterialRenderer::PipelineMaterialRenderer(",
                              "uses.QueryUse(key,usage,closure) && usage==::hgl::render::vulkan::ResourceUsage::Write"),
              "BO-34 只能复用同代际已登记的 Write 保活");

        // 34d：身份→用途登记只有一处，口径为 Read（间接绘制只读模型数据）。
        Check(CountOccurrences(src, "cmd->RecordResourceUse(key,::hgl::render::vulkan::ResourceUsage::Read,lease)") == 1,
              "BO-34 身份→用途登记必须只有一处，且口径为 Read");
        Check(CountOccurrences(src, "RecordModelIndirectUse(cmd, owner)") == 1,
              "BO-34 聚合入口必须逐条委托单缓冲入口（不得存在两套登记语义）");

        // 34e：聚合覆盖四类数据，第四类取自 TransformAssignmentBuffer 的 L2W 表。
        Check(SegmentContains(src, "const ::hgl::render::vulkan::BufferOwner *owners[4] =",
                              "::hgl::render::vulkan::FrameDiag first_refusal{",
                              "batch->mesh_draw_params_buffer,"),
              "BO-34 聚合必须覆盖 per-draw 参数表");
        Check(SegmentContains(src, "const ::hgl::render::vulkan::BufferOwner *owners[4] =",
                              "::hgl::render::vulkan::FrameDiag first_refusal{",
                              "batch->l2w_index_buffer,"),
              "BO-34 聚合必须覆盖 L2W 索引表");
        Check(SegmentContains(src, "const ::hgl::render::vulkan::BufferOwner *owners[4] =",
                              "::hgl::render::vulkan::FrameDiag first_refusal{",
                              "batch->material_data_index_rows_buffer,"),
              "BO-34 聚合必须覆盖 DataIndex 行表");
        Check(SegmentContains(src, "const ::hgl::render::vulkan::BufferOwner *owners[4] =",
                              "::hgl::render::vulkan::FrameDiag first_refusal{",
                              "transform_buffer ? transform_buffer->GetTransformDataBuffer() : nullptr"),
              "BO-34 聚合必须覆盖 L2W 变换表，且 transform_buffer 为空时取空");

        // 34f：空指针跳过不计失败；失败逐条计数并保留首个诊断。
        Check(SegmentContains(src, "for (const ::hgl::render::vulkan::BufferOwner *owner : owners)",
                              "if (refused_count)",
                              "if (nullptr == owner)"),
              "BO-34 空数据指针必须跳过（批本来就可能没有该类数据）");
        Check(SegmentContains(src, "if (nullptr == owner)",
                              "if (refused_count)",
                              "continue;"),
              "BO-34 空数据指针必须 continue 而不是计入被拒");
        Check(CountOccurrences(src, "if (1 == refused)") == 1,
              "BO-34 必须保留首个非 Ok 诊断（不得用末次覆盖）");
        Check(CountOccurrences(src, "\"model-indirect-uses-registered\"") == 1,
              "BO-34 全部成功必须返回 model-indirect-uses-registered");

        // 34g：生产下发点必须在 PushRootAddresses 之前登记，并消费结果（被拒即跳过本批）。
        Check(CountOccurrences(src, "RecordModelIndirectUses(cmd_buf, owner_batch, transform_buffer, &model_use_refused)") == 1,
              "BO-34 生产下发点必须经批级聚合入口登记");
        Check(SegmentContains(src, "uint32_t model_use_refused = 0;",
                              "owner_batch->material_data_index_rows_buffer",
                              "scene::PushRootAddresses("),
              "BO-34 登记必须先于根地址下发（下发即产生 GPU 读依赖）");
        Check(CountOccurrences(src, "if (0 != model_use_refused)") == 1,
              "BO-34 登记失败必须被消费");
        Check(SegmentContains(src, "if (0 != model_use_refused)",
                              "scene::PushRootAddresses(",
                              "continue;"),
              "BO-34 登记被拒必须跳过本批（不得按未登记的地址继续读）");
        Check(CountOccurrences(src, "model_indirect_use_refused_logged_ = true;") == 1,
              "BO-34 告警闩必须恰好置位一处");
    }

    // ── BO-35：阴影 pass 附件写用途登记契约（rh6-shadow）──────────────────────────
    // 运行时行为由真机用例 TestShadowUsesGPU 覆盖（真实离屏目标 + 真实提交 + 完成证明
    // + 收敛 + 多 strip 全新集合）。这里钉的是**结构**：附件身份全仓只有一份实现、
    // 登记语义只在 ShadowPassUse 落地一次、生产接线在 RenderDrawOnly 之前且只告警一次。
    void TestShadowUseContract()
    {
        AnsiString key_hdr, use_hdr, use_src, rtd, sc, runner_hdr, runner;
        if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKRenderTarget.h"), key_hdr) ||
            !ReadSource(OS_TEXT("inc/hgl/ecs/support/render/ShadowPassUse.h"), use_hdr) ||
            !ReadSource(OS_TEXT("src/ecs/support/render/ShadowPassUse.cpp"), use_src) ||
            !ReadSource(OS_TEXT("src/Render/Vulkan/VKRenderTargetData.cpp"), rtd) ||
            !ReadSource(OS_TEXT("src/Render/Vulkan/VKSwapchainRenderTarget.cpp"), sc) ||
            !ReadSource(OS_TEXT("inc/hgl/ecs/support/render/WorldRenderRunner.h"), runner_hdr) ||
            !ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"), runner))
        {
            Check(false, "BO-35 阴影登记相关头/源必须可读");
            return;
        }

        // 35a：附件身份只有一份实现，事务侧两处调用方都用它（不得再有私有副本）。
        Check(CountOccurrences(key_hdr, "inline ResourceIdentity MakeAttachmentResourceIdentity(Texture2D *tex)") == 1,
              "BO-35 附件身份必须只有一处导出实现");
        Check(SegmentContains(key_hdr, "inline ResourceIdentity MakeAttachmentResourceIdentity(Texture2D *tex)",
                              "class IRenderTarget",
                              "return MakeResourceIdentity(tex->GetHandle());"),
              "BO-35 附件身份必须取纹理本体登记句柄（未登记 ⇒ 空身份，fail-closed）");
        Check(CountOccurrences(rtd, "MakeAttachmentResourceIdentity(") == 2,
              "BO-35 离屏事务必须对颜色与深度各用一次统一身份");
        Check(CountOccurrences(rtd, "MakeAttachmentKey(") == 0,
              "BO-35 离屏侧不得保留私有附件键副本");
        Check(CountOccurrences(sc, "MakeSwapchainAttachmentKey") == 0,
              "BO-35 交换链侧不得保留私有附件键副本");
        Check(CountOccurrences(sc, "MakeAttachmentResourceIdentity(") == 5,
              "BO-35 交换链事务必须全部改用统一身份");

        // 35b：两个入口（单附件身份 / 目标聚合）+ 生产告警闩，不多不少。
        Check(CountOccurrences(use_hdr, "::hgl::render::vulkan::FrameDiag RecordShadowAttachmentUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,") == 1,
              "BO-35 必须声明唯一的单附件身份入口");
        Check(CountOccurrences(use_hdr, "::hgl::render::vulkan::FrameDiag RecordShadowTargetUses(::hgl::render::vulkan::RenderCmdBuffer *cmd,") == 1,
              "BO-35 必须声明唯一的目标聚合入口");
        Check(CountOccurrences(use_hdr, "uint32_t *refused_count = nullptr);") == 1,
              "BO-35 聚合入口必须可回填被拒条数（默认参数不强制调用方接收）");
        Check(CountOccurrences(runner_hdr, "bool shadow_use_refused_logged_ = false;") == 1,
              "BO-35 必须有每实例一次性「阴影附件用途被拒」告警闩");

        // 35c：参数门口径与次序——先 cmd 再 attachment / target，再空目标门。
        Check(CountOccurrences(use_src, "\"shadow-use-cmd-null\"") == 2,
              "BO-35 两个入口都必须点名 shadow-use-cmd-null");
        Check(CountOccurrences(use_src, "\"shadow-use-attachment-null\"") == 1,
              "BO-35 单附件入口必须点名 shadow-use-attachment-null");
        Check(CountOccurrences(use_src, "\"shadow-use-target-null\"") == 1,
              "BO-35 聚合入口必须点名 shadow-use-target-null");
        Check(CountOccurrences(use_src, "\"shadow-target-no-attachment\"") == 1,
              "BO-35 无附件目标必须 fail-closed（不静默当成成功）");
        Check(SegmentContains(use_src, "::hgl::render::vulkan::FrameDiag RecordShadowAttachmentUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,",
                              "::hgl::render::vulkan::FrameDiag RecordShadowTargetUses(",
                              "\"shadow-use-attachment-null\""),
              "BO-35 单附件入口必须先验 cmd 再验 attachment");
        Check(SegmentContains(use_src, "::hgl::render::vulkan::FrameDiag RecordShadowTargetUses(::hgl::render::vulkan::RenderCmdBuffer *cmd,",
                              "::hgl::render::vulkan::FrameDiag first_refusal{",
                              "\"shadow-use-target-null\""),
              "BO-35 聚合入口必须先验 cmd 再验 target");
        Check(SegmentContains(use_src, "const uint32_t color_count = target->GetColorCount();",
                              "::hgl::render::vulkan::FrameDiag first_refusal{",
                              "if (0 == color_count && nullptr == depth)"),
              "BO-35 空目标门必须同时看颜色数与深度");

        // 35d：状态门 reason 取当前状态名（不猜完成、不替调用方丢弃旧用途）。
        Check(SegmentContains(use_src, "::hgl::render::vulkan::FrameDiag RecordShadowAttachmentUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,",
                              "::hgl::render::vulkan::FrameDiag RecordShadowTargetUses(",
                              "::hgl::render::vulkan::ResourceUseSetState::Recording != use_set.GetState()"),
              "BO-35 单附件入口必须先过 Recording 状态门");
        Check(SegmentContains(use_src, "::hgl::render::vulkan::FrameDiag RecordShadowAttachmentUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,",
                              "::hgl::render::vulkan::FrameDiag RecordShadowTargetUses(",
                              "::hgl::render::vulkan::ResourceUseSetStateName(use_set.GetState())"),
              "BO-35 状态门拒绝的 reason 必须是当前状态名");

        // 35e：身份→用途登记只有一处，且与事务侧同一身份实现。
        Check(CountOccurrences(use_src, "cmd->RecordResourceUse(::hgl::render::vulkan::MakeAttachmentResourceIdentity(attachment), usage, lease)") == 1,
              "BO-35 身份→用途登记必须只有一处，且用统一附件身份");
        Check(CountOccurrences(use_src, "RecordShadowAttachmentUse(cmd, color, ::hgl::render::vulkan::ResourceUsage::Write)") == 1,
              "BO-35 颜色附件必须逐槽委托单附件入口且口径为 Write");
        Check(CountOccurrences(use_src, "RecordShadowAttachmentUse(cmd, depth, ::hgl::render::vulkan::ResourceUsage::Write)") == 1,
              "BO-35 深度附件必须委托同一入口且口径为 Write");

        // 35f：缺省附件跳过不计失败；失败逐条计数并保留首个诊断。
        Check(SegmentContains(use_src, "for (uint32_t i = 0; i < color_count; ++i)",
                              "if (depth)",
                              "if (nullptr == color)"),
              "BO-35 空颜色槽必须跳过（该槽位没有附件）");
        Check(SegmentContains(use_src, "if (nullptr == color)",
                              "if (depth)",
                              "continue;"),
              "BO-35 空颜色槽必须 continue 而不是计入被拒");
        Check(CountOccurrences(use_src, "if (1 == refused)") == 2,
              "BO-35 颜色与深度两路都必须只保留首个非 Ok 诊断");
        Check(CountOccurrences(use_src, "\"shadow-uses-registered\"") == 1,
              "BO-35 全部成功必须返回 shadow-uses-registered");
        Check(SegmentContains(use_src, "uint32_t refused = 0;",
                              "if (nullptr == cmd)",
                              "*refused_count = 0;"),
              "BO-35 出参必须先清零（参数门失败时不得留残值）");

        // 35g：生产接线必须在 RenderDrawOnly 之前登记，并消费结果（fail-closed：
        // 登记失败放弃本 pass 绘制，不得只告警继续）。
        Check(CountOccurrences(runner, "RecordShadowTargetUses(render_core->GetRenderCmd(), current_target, &shadow_use_refused)") == 1,
              "BO-35 生产下发点必须经目标聚合入口登记");
        Check(SegmentContains(runner, "route = req.is_shadow_pass",
                              "pass_scope.BeginRoute(route);",
                              "RenderPassRoute::ShadowMap")
                  && SegmentContains(runner, "bool shadow_uses_ok = true;",
                                     "const uint64_t probe_draw_start",
                                     "if (shadow_route)")
                  && SegmentContains(runner, "bool shadow_uses_ok = true;",
                                     "const uint64_t probe_draw_start",
                                     "RecordShadowTargetUses("),
              "BO-35 登记必须只在阴影 pass 且先于绘制下发");
        Check(CountOccurrences(runner, "if (!shadow_use_diag.Ok())") == 1,
              "BO-35 登记失败必须被消费（不得只告警）");
        Check(CountOccurrences(runner, "shadow_uses_ok = false;") == 1,
              "BO-35 登记失败必须清除本 pass 的绘制许可");
        Check(SegmentContains(runner, "if (shadow_uses_ok)",
                              "const uint64_t probe_submit_start",
                              "RenderDrawOnly("),
              "BO-35 只有在用途登记成功时才允许 RenderDrawOnly");
        Check(CountOccurrences(runner, "shadow_use_refused_logged_ = true;") == 1,
              "BO-35 告警闩必须恰好置位一处");
    }

    // ── BO-36：离屏「完成证明 → 用途集合」收敛契约（rh6-offscreen）────────────────
    // 运行时行为由真机用例 TestOffscreenUsesGPU 覆盖（无手动收敛的多轮槽复用、未提交
    // 复用、幂等回报、未知凭据 fail-closed、关闭账目归零）。这里钉的是**结构**：收敛
    // 只有一份实现、两条路径各接一次、无在飞即放行（不误锁）、回报被拒与仍有在飞必须
    // 硬阻塞，关闭路径由所有者确认重置。交换链侧同构缺口本节点未处理，故一并钉住现状。
    void TestOffscreenUseConvergeContract()
    {
        AnsiString hdr, rtd, sc, schdr;
        if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKRenderTargetData.h"), hdr) ||
            !ReadSource(OS_TEXT("src/Render/Vulkan/VKRenderTargetData.cpp"), rtd) ||
            !ReadSource(OS_TEXT("src/Render/Vulkan/VKSwapchainRenderTarget.cpp"), sc) ||
            !ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKRenderTargetSwapchain.h"), schdr))
        {
            Check(false, "BO-36 离屏收敛相关头/源必须可读");
            return;
        }

        // 36a：收敛入口只声明一次、只实现一次。
        Check(CountOccurrences(hdr, "bool TxConvergeUseSet(uint32_t slot,uint64_t qid,") == 1,
              "BO-36 用途收敛必须只声明一处");
        Check(CountOccurrences(rtd, "bool RenderTargetData::TxConvergeUseSet(uint32_t slot,uint64_t qid,") == 1,
              "BO-36 用途收敛必须只实现一处");

        // 36b：两条收敛路径各接一次，且都排在引用退休之前（先证明用途，再销事务引用）。
        Check(CountOccurrences(rtd, "if(!TxConvergeUseSet(slot,qid,deps,\"slot-reuse\"))") == 1,
              "BO-36 槽复用路径必须接入用途收敛且只接一次");
        Check(CountOccurrences(rtd, "proven = TxConvergeUseSet(slot,qid,deps,why);") == 1,
              "BO-36 关闭路径必须接入用途收敛且只接一次");
        Check(SegmentContains(rtd, "if(!TxConvergeUseSet(slot,qid,deps,\"slot-reuse\"))",
                              "void RenderTargetData::TxRetireAll(",
                              "if(!TxRetireActiveRefs(tx,\"slot-reuse\"))"),
              "BO-36 槽复用必须先收敛用途再退休引用");
        Check(SegmentContains(rtd, "proven = TxConvergeUseSet(slot,qid,deps,why);",
                              "// 未提交：设备已静默",
                              "proven = TxRetireActiveRefs(tx,why);"),
              "BO-36 关闭路径必须先收敛用途再退休引用");

        // 36c：无命令单元 / 无在飞提交 ⇒ 放行（未接入路径零行为变化；历史已清空不得误锁）。
        Check(SegmentContains(rtd, "bool RenderTargetData::TxConvergeUseSet(uint32_t slot,uint64_t qid,",
                              "bool RenderTargetData::TxConvergeForReuse(uint32_t slot)",
                              "RenderCmdBuffer *cmd = (cmd_bufs && slot<slot_count) ? cmd_bufs[slot] : nullptr;"),
              "BO-36 必须按槽取命令单元（越界/空数组不得解引用）");
        Check(SegmentContains(rtd, "bool RenderTargetData::TxConvergeUseSet(uint32_t slot,uint64_t qid,",
                              "bool RenderTargetData::TxConvergeForReuse(uint32_t slot)",
                              "if(rep.submits_live==0u)"),
              "BO-36 无在飞提交必须直接放行（不得按已清空的凭据硬回报）");
        Check(SegmentContains(rtd, "if(rep.submits_live==0u)",
                              "bool RenderTargetData::TxConvergeForReuse(uint32_t slot)",
                              "if(qid==0u)"),
              "BO-36 无在飞的放行必须先于队列身份门");

        // 36d：有在飞时缺队列身份必须硬失败，不得伪造完成。
        Check(CountOccurrences(rtd, "\"[RenderTargetData] 用途收敛缺少队列身份 slot={} ({})\"") == 1,
              "BO-36 缺队列身份必须如实报错");
        Check(SegmentContains(rtd, "if(qid==0u)",
                              "bool RenderTargetData::TxConvergeForReuse(uint32_t slot)",
                              "return(false);"),
              "BO-36 缺队列身份必须返回 false（硬阻塞）");

        // 36e：逐依赖回报完成，任一被拒即硬失败；回报后仍有在飞也硬失败。
        Check(SegmentContains(rtd, "bool RenderTargetData::TxConvergeUseSet(uint32_t slot,uint64_t qid,",
                              "bool RenderTargetData::TxConvergeForReuse(uint32_t slot)",
                              "us.ReportCompletion(qid,deps[i].token.submit_serial,"),
              "BO-36 必须用事务凭据的 submit_serial 回报用途完成");
        Check(CountOccurrences(rtd, "\"[RenderTargetData] 用途完成回报被拒 slot={} serial={} status={} reason={} ({})\"") == 1,
              "BO-36 回报被拒必须如实报出状态与原因");
        Check(CountOccurrences(rtd, "\"[RenderTargetData] 用途仍有未证明提交 slot={} live={} deps={} ({})\"") == 1,
              "BO-36 两套账不一致必须如实报出");
        Check(SegmentContains(rtd, "// 事务已证明完成，用途集合却还挂着未证明的提交",
                              "bool RenderTargetData::TxConvergeForReuse(uint32_t slot)",
                              "if(rep.submits_live>0u)"),
              "BO-36 回报后必须复查在飞数（不一致不得当作收敛）");

        // 36f：关闭路径由所有者确认重置；被拒不阻断销毁但必须报出来。
        Check(CountOccurrences(rtd, "cmd->ConfirmUseReset(\"rt-clear\")") == 1,
              "BO-36 关闭路径必须确认用途重置且只确认一次");
        Check(CountOccurrences(rtd, "\"[RenderTargetData] Clear 用途重置被拒 slot={} status={} reason={} ({})\"") == 1,
              "BO-36 关闭重置被拒必须告警（不静默销账）");
        Check(SegmentContains(rtd, "proven = TxRetireActiveRefs(tx,why);",
                              "// 未提交：设备已静默",
                              "cmd->ConfirmUseReset(\"rt-clear\")"),
              "BO-36 确认重置必须排在引用退休成功之后");

        // image 命令独立于槽事务：复用前收敛本 image，关闭前收敛全部 image，
        // 所有者关闭入口亦按 image 收敛（c06-bare-render-path）。
        Check(CountOccurrences(sc, "TxConvergeUseSet(") == 4,
              "BO-36 交换链用途收敛必须覆盖复用、关闭与所有者关闭入口（含一处实现）");
        Check(CountOccurrences(sc, "TxConvergeUseSet(cb,\"image-reuse\")") == 1
              && CountOccurrences(sc, "TxConvergeUseSet(swapchain->sc_image[image].cmd_buf,\"rt-destroy\")")==1,
              "BO-36 必须按 image 收敛，不借用 slot 事务的依赖表");

        // 36g：所有者关闭入口（c06-bare-render-path）只声明/实现一次，且必须先证明
        // 在飞提交、再由所有者收回用途槽——只证明不收回，退休侧仍判 Pending。
        Check(CountOccurrences(schdr, "bool ConvergeCommandUsesForClose(const char *why);") == 1,
              "BO-36 所有者关闭入口必须只声明一处");
        Check(CountOccurrences(sc, "bool SwapchainRenderTarget::ConvergeCommandUsesForClose(const char *why)") == 1,
              "BO-36 所有者关闭入口必须只实现一处");
        Check(SegmentContains(sc, "bool SwapchainRenderTarget::ConvergeCommandUsesForClose(const char *why)",
                              "SwapchainRenderTarget::~SwapchainRenderTarget()",
                              "if(!TxConvergeUseSet(cmd,why))"),
              "BO-36 所有者关闭入口必须先按 image 证明在飞提交");
        Check(SegmentContains(sc, "if(!TxConvergeUseSet(cmd,why))",
                              "SwapchainRenderTarget::~SwapchainRenderTarget()",
                              "cmd->ConfirmUseReset(why)"),
              "BO-36 所有者关闭入口必须由所有者收回用途槽");
    }

    // ── CG：生产 choke point 覆盖闭合契约（rh6-coverage-gate）─────────────────────
    // BO-30..36 钉的是各路径**内部**语义；这里钉的是**清单本身**：每个生产登记入口
    // 出现几次、有没有活的生产调用点、哪些路径不属于用途登记家族、每条路径的真机
    // 用例是否仍注册在 CTest 里。新增/挪动登记点会让计数失配 ⇒ 强制更新覆盖矩阵，
    // 而不是让新路径悄悄绕过门禁。诚实边界：只能覆盖已枚举文件，全新文件需人工入表。
    void TestChokeCoverageContract()
    {
        AnsiString pmr, shadow, cull_use, cull_sys, upload, rtd, sc, fps, wr, rb_tex, rb_buf, cmake, up_test, text_src;
        if (!ReadSource(OS_TEXT("src/ecs/support/pipeline/PipelineMaterialRenderer.cpp"), pmr) ||
            !ReadSource(OS_TEXT("src/ecs/support/render/ShadowPassUse.cpp"), shadow) ||
            !ReadSource(OS_TEXT("src/ecs/support/cull/CullComputeUse.cpp"), cull_use) ||
            !ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull_sys) ||
            !ReadSource(OS_TEXT("src/Scene/module/GpuUploadQueue.cpp"), upload) ||
            !ReadSource(OS_TEXT("src/Render/Vulkan/VKRenderTargetData.cpp"), rtd) ||
            !ReadSource(OS_TEXT("src/Render/Vulkan/VKSwapchainRenderTarget.cpp"), sc) ||
            !ReadSource(OS_TEXT("src/ecs/support/render/FramePassScheduler.cpp"), fps) ||
            !ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"), wr) ||
            !ReadSource(OS_TEXT("src/Render/Vulkan/VKTextureReadback.cpp"), rb_tex) ||
            !ReadSource(OS_TEXT("src/Render/Vulkan/VKBufferReadback.cpp"), rb_buf) ||
            !ReadSource(OS_TEXT("src/ecs/CMakeLists.txt"), cmake) ||
            !ReadSource(OS_TEXT("src/ecs/support/text/TextRenderPipeline.cpp"), text_src) ||
            !ReadSource(OS_TEXT("src/ecs/tests/TestTextureUploadRetireGPU.cpp"), up_test))
        {
            Check(false, "CG choke 清单相关源文件必须全部可读");
            return;
        }

        // CG-1：命令缓冲用途登记家族的入口计数（main-draw / model-indirect / shadow / compute / upload）。
        Check(CountOccurrences(pmr, "RecordResourceUse(") == 1,
              "CG-1 主绘制与模型间接共用唯一 Read 登记");
        Check(CountOccurrences(shadow, "RecordResourceUse(") == 1,
              "CG-1 阴影附件用途登记必须只有一处实现");
        // c24a-texture-use-reg 后，本文件同时承载「缓冲用途」与「纹理用途」两条入口，
        // 两者都必须经 `RecordDispatchUse`：计数因此为 2，且仍**只在本文件**出现
        //（下面另有断言钉住实现文件唯一）。
        Check(CountOccurrences(cull_use, "RecordDispatchUse(") == 2,
              "CG-1 计算派发用途登记必须只有一处实现（缓冲/纹理两条入口都在同一文件）");
        Check(CountOccurrences(upload, "RecordResourceUse(") == 1,
              "CG-1 上传源纹理 Read 登记必须只有一处");
        Check(CountOccurrences(upload, "RecordResourceUseWithDeps(") == 1,
              "CG-1 上传目标 Write 登记必须只有一处且走带依赖版本");

        // CG-10（c24a-texture-use-reg）：纹理用途登记的两处 CPU 可判定站点。
        //
        // 为什么钉这两处而不是"全量覆盖"：bindless 材质采样是着色器按行号间接寻址，
        // CPU 在录制期无法枚举「本次 draw 采了哪几张图」，因此材质采样**不在**本矩阵内
        //（归 c24d-material-texture-uses）。这两处是引擎自己知道纹理是谁的站点：
        //   · compute（HZB 归约）——把自己当输入的深度纹理登记为 Read；
        //   · Text——字体图集纹理经同一 Text 写入口登记为 Read。
        Check(CountOccurrences(cull_sys, "RecordComputeTextureUse(cmd, depth, ::hgl::render::vulkan::ResourceUsage::Read)") == 1,
              "CG-10 HZB 归约必须登记深度纹理 Read 用途（唯一站点）");
        Check(CountOccurrences(cull_use, "RecordDispatchUse(identity,usage)") == 1,
              "CG-10 纹理用途必须经统一 compute 写入口（不得另开一套）");
        Check(CountOccurrences(text_src, "MakeAttachmentResourceIdentity(texture)") == 1,
              "CG-10 Text 图集用例必须复用附件同一身份规则（不得自造身份）");
        Check(CountOccurrences(text_src, "Text:font_atlas") == 1,
              "CG-10 Text 图集用途必须在绘制登记里被点名（漏点即漏登记）");

        // CG-9：cull 诊断缓冲的生命周期边界（rh6-cull-diagnostic-lifecycle）。
        // 诊断缓冲是独立所有权链（生产写 + capture 读回），不能与 4 个 meshlet 工作项句柄
        // 混为同一验收结论；这里钉住它已有的两条安全依据，避免后续接线把它当「无主缓冲」。
        Check(CountOccurrences(cull_sys, "DeclareShadowBuffer(cull_diagnostic_buffer_,") == 1,
              "CG-9 诊断缓冲写侧必须且只能有一处调度器声明");
        Check(CountOccurrences(cull_sys, "ReadbackBuffer(") >= 1,
              "CG-9 诊断缓冲读回必须走统一读回入口（不得裸 Map 生产内存）");
        Check(CountOccurrences(rb_buf, "GetReadbackQueue()") == 1,
              "CG-9 读回队列只能有一处取得点");
        Check(CountOccurrences(rb_buf, "WaitQueueBounded(") == 1 &&
              CountOccurrences(rb_buf, "WaitQueue()") == 0,
              "CG-9/L3-1c 读回前排空必须有界（token 证据），不得回到无界队列等待");
        Check(CountOccurrences(rb_buf, "SubmitDetailed(") == 1 &&
              CountOccurrences(rb_buf, "WaitSubmissionComplete(") == 1,
              "CG-9 读回提交必须有界证明完成（token + 有界等待），不得无界等待");

        // CG-2：登记入口必须有活的生产调用点（防「钉了入口却没人调」的假覆盖）。
        Check(CountOccurrences(pmr, "RecordIndirectDrawUse(cmd_buf,") == 1,
              "CG-2 主绘制必须有且只有一处生产调用点");
        Check(CountOccurrences(pmr, "RecordModelIndirectUses(cmd_buf,") == 1,
              "CG-2 模型间接必须有且只有一处生产调用点");
        Check(CountOccurrences(wr, "RecordShadowTargetUses(") == 1,
              "CG-2 阴影用途必须由 WorldRenderRunner 实际调用一次");
        Check(CountOccurrences(cull_sys, "RecordCullDispatchUses(cmd)") == 2,
              "CG-2 剔除两条派发路径都必须登记用途");
        Check(CountOccurrences(cull_sys, "bool GPUCullSystem::RecordCullDispatchUses(") == 1,
              "CG-2 剔除用途登记必须只有一份实现");
        Check(CountOccurrences(wr, "CommitPartHistoryFrameStatus(queue_status)") == 1
              && CountOccurrences(wr, "NotifyMainCullSubmitStatus(::hgl::render::vulkan::SyncSubmitStatus::Submitted)") == 1
              && CountOccurrences(wr, "FreezeModelBatchDemandFeedbackSubmission()") == 2,
              "CG-2 主帧三态队列结果必须驱动历史/反馈票据/主 cull 提交状态");

        // CG-3：渲染目标家族走事务引用取得（不是 RecordResourceUse），计数同样钉死。
        Check(CountOccurrences(rtd, "tx.AcquireResource(MakeAttachmentResourceIdentity(") == 2,
              "CG-3 离屏颜色/深度附件各一处 Write 引用取得");
        Check(CountOccurrences(sc, "tx.AcquireResource(") == 4,
              "CG-3 交换链四处引用取得（颜色/深度/present 读/复用租约）现状固定");
        Check(CountOccurrences(rtd, "RecordResourceUse(") == 0 &&
              CountOccurrences(sc, "RecordResourceUse(") == 0,
              "CG-3 渲染目标不得混用命令缓冲登记家族（两套账不得交叉）");

        // CG-4：不属于用途登记的路径必须保持为零，避免被误计入覆盖矩阵。
        Check(CountOccurrences(fps, "RecordResourceUse(") == 0 &&
              CountOccurrences(fps, "RecordDispatchUse(") == 0,
              "CG-4 FramePassScheduler 走 sync-trace，不是用途登记 choke");
        Check(CountOccurrences(wr, "RecordResourceUse(") == 0,
              "CG-4 WorldRenderRunner 只经 ShadowPassUse 登记，不得自行登记");

        // L3-1b：读回自身不再是「无用途登记」的旁路 —— 源资源必须登记 Read 用途。
        // 登记逻辑收敛在 ReadbackRetirement.h 的单一 helper，两个读回实现都只经它登记，
        // 避免各自复制一份语义不同的登记代码。
        Check(CountOccurrences(rb_tex, "RecordReadbackSourceReadUse(") >= 1 &&
              CountOccurrences(rb_buf, "RecordReadbackSourceReadUse(") >= 1,
              "L3-1b 读回路径必须登记源资源 Read 用途");
        Check(CountOccurrences(rb_tex, "RecordResourceUse(") == 0 &&
              CountOccurrences(rb_buf, "RecordResourceUse(") == 0,
              "L3-1b 读回登记只能经统一 helper，不得各自直写用途集合");

        // CG-5：每条路径的真机用例必须仍注册在 CTest（标签过滤不可用，只能按名锚定）。
        const char *gpu_cases[] = {
            "TestMainDrawUsesGPU", "TestModelIndirectUsesGPU", "TestShadowUsesGPU",
            "TestComputeUsesGPU", "TestOffscreenUsesGPU", "TestTextureUploadRetireGPU",
            "TestReadbackTrackedGPU",
        };
        for (const char *name : gpu_cases)
        {
            const AnsiString add = AnsiString("add_ecs_test(") + name + " ";
            const AnsiString reg = AnsiString("NAME ") + name;
            const AnsiString msg_add = AnsiString("CG-5 ") + name + " 必须注册构建目标";
            const AnsiString msg_reg = AnsiString("CG-5 ") + name + " 必须注册为 CTest 项（否则覆盖矩阵失真）";
            Check(CountOccurrences(cmake, add.c_str()) == 1, msg_add.c_str());
            Check(CountOccurrences(cmake, reg.c_str()) == 1, msg_reg.c_str());
        }

        // CG-6：上传轮次基线口径——读回常驻设施必须先预热，再采样 tracked0。
        // 这是本节点捕获的跨节点回归：读回队列懒创建的 16 个 VkFence 若落在基线之外，
        // 「轮次追踪数回到基线」永远不成立。预热必须早于第一轮基线采样。
        Check(CountOccurrences(up_test, "Check(device->GetReadbackQueue() != nullptr,") == 1,
              "CG-6 上传用例必须预热读回托管队列（轮次基线只度量本轮资源）");
        Check(SegmentContains(up_test, "Check(device->GetReadbackQueue() != nullptr,",
                              "int main(",
                              "const size_t     tracked0  = device->GetTrackedObjectCount();"),
              "CG-6 读回预热必须排在首轮基线采样之前");
    }
    // ── C11：内容来源契约（试点无损卸载的前提）────────────────────────────
    void TestBufferContentSourceContract()
    {
        BufferContentSource source;
        Check(source.GetAbility() == BufferContentAbility::NoSource,
              "CS-1 未捕获时能力必须是 NoSource");
        Check(!source.HasLatestContent(), "CS-1 未捕获时不得声称有最新内容");

        uint8 out[16] = {};
        uint64 version = 0;
        Check(!source.CopyLatest(out, sizeof(out), 0, version),
              "CS-1 无镜像时不得拷出内容");

        const uint32 indices[3] = {7, 8, 9};
        Check(source.Capture(indices, sizeof(indices), 1), "CS-2 合法捕获必须成功");
        Check(source.GetAbility() == BufferContentAbility::CpuMirror,
              "CS-2 捕获后能力必须是 CPU 镜像");
        Check(source.GetVersion() == 1 && source.GetByteSize() == sizeof(indices),
              "CS-2 版本与字节数必须如实记录");
        Check(source.HasLatestContent(), "CS-2 捕获后必须可判定为可恢复");

        // 失败捕获不得破坏现有镜像。
        Check(!source.Capture(nullptr, sizeof(indices), 2), "CS-3 空指针必须被拒");
        Check(!source.Capture(indices, 0, 2), "CS-3 零字节必须被拒");
        Check(!source.Capture(indices, sizeof(indices), 0), "CS-3 零版本必须被拒");
        Check(source.GetVersion() == 1 && source.HasLatestContent(),
              "CS-3 失败捕获不得改变现有内容来源");

        memset(out, 0, sizeof(out));
        Check(source.CopyLatest(out, sizeof(out), 1, version) &&
              version == 1 && memcmp(out, indices, sizeof(indices)) == 0,
              "CS-4 同版本必须拷出完全一致的字节");

        Check(!source.CopyLatest(out, sizeof(out), 99, version) && version == 0,
              "CS-4 版本不符必须拒绝且不回报版本");
        Check(!source.CopyLatest(out, sizeof(indices) - 1, 1, version),
              "CS-4 容量不足必须拒绝");

        const uint32 newer[2] = {42, 43};
        Check(source.Capture(newer, sizeof(newer), 2), "CS-5 重传必须可推进版本");
        Check(!source.CopyLatest(out, sizeof(out), 1, version),
              "CS-5 旧版本在重传后必须不再可取");
        Check(source.CopyLatest(out, sizeof(out), 2, version) && version == 2,
              "CS-5 新版本必须可取");

        // 版本必须严格前移：同版本重传与版本回退都不能把内容「复活」。
        const uint32 regress[2] = {7, 7};
        Check(!source.Capture(regress, sizeof(regress), 2),
              "CS-5b 同版本重传必须被拒");
        Check(!source.Capture(regress, sizeof(regress), 1),
              "CS-5b 版本回退必须被拒");
        Check(source.GetVersion() == 2 && source.GetByteSize() == sizeof(newer),
              "CS-5b 被拒的重传不得改变已记录的内容");

        source.Invalidate();
        Check(source.GetAbility() == BufferContentAbility::NoSource &&
              !source.HasLatestContent(),
              "CS-6 作废后不得再声称可无损恢复");
        Check(!source.CopyLatest(out, sizeof(out), 0, version),
              "CS-6 作废后不得拷出旧镜像");
        Check(source.GetVersion() == 2,
              "CS-6 作废必须保留版本水位，否则旧内容可用低版本重新入册");
        Check(!source.Capture(regress, sizeof(regress), 2) &&
              !source.Capture(regress, sizeof(regress), 1),
              "CS-6 作废后同版本或更低版本仍不得重新捕获");
        Check(source.Capture(newer, sizeof(newer), 3),
              "CS-6 作废后更高版本必须可重新捕获");
        Check(source.HasLatestContent() && source.GetVersion() == 3,
              "CS-6 重新捕获后必须恢复可恢复状态");
        source.Invalidate();

        // 载荷侧委托：BufferOwner 只转发，不另存一份状态。
        // 但「捕获」是唯一入口，必须先过内容范围证明（BO-38）与写入权威门禁（BO-39）。
        struct ContentProbe : BufferOwner
        {
            BufferContentRange range;

            ContentProbe() { buffer_kind = BufferKind::Unknown; }

            BufferContentRange GetContentRange() const noexcept override { return range; }
            BufferContentWriteAuthority GetContentWriteAuthority() const noexcept override
            {
                return BufferContentWriteAuthority::CpuManaged;
            }
        };

        ContentProbe probe;
        Check(!probe.GetContentSource().HasLatestContent(), "CS-7 新载荷默认无内容来源");

        // 没有范围证明 ⇒ 捕获必须被拒（不得把任意长度当成全量内容）。
        Check(!probe.CaptureContent(indices, sizeof(indices), 3),
              "CS-7 无内容范围证明的载荷不得捕获内容");
        Check(!probe.GetContentSource().HasLatestContent(),
              "CS-7 被拒的捕获不得留下内容来源");

        probe.range.offset    = 0;
        probe.range.byte_size = sizeof(indices);
        probe.range.exclusive = true;

        Check(probe.CaptureContent(indices, sizeof(indices), 3), "CS-7 证明齐全后必须能捕获内容");
        Check(probe.GetContentSource().GetVersion() == 3, "CS-7 载荷必须保留版本");
        probe.InvalidateContent();
        Check(!probe.GetContentSource().HasLatestContent(), "CS-7 载荷必须能作废内容");

        // CS-8：版本水位耗尽时不得回绕成「旧内容重新变成最新」。
        {
            BufferContentSource exhaust;

            Check(exhaust.Capture(indices, sizeof(indices), UINT64_MAX),
                  "CS-8 允许捕获到水位上限");
            Check(exhaust.GetVersion() == UINT64_MAX, "CS-8 水位必须如实记录");
            Check(exhaust.NextVersion() == 0,
                  "CS-8 水位耗尽时下一个版本必须是 0（非法值）");
            Check(!exhaust.Capture(indices, sizeof(indices), exhaust.NextVersion()),
                  "CS-8 水位耗尽后不得再接受任何捕获（回绕会把旧镜像当最新）");
            Check(exhaust.GetVersion() == UINT64_MAX && exhaust.HasLatestContent(),
                  "CS-8 被拒的捕获不得改变已记录的水位与内容");
        }
    }

    // ── BO-38：内容捕获的范围证明（全量 / 独占 / 拒绝后保持旧状态）──────────
    //
    // 反例形态：共享池段（偏移非 0）、子分配（范围大于逻辑内容）、部分写入
    // （提交字节数少于逻辑内容）。旧实现只看 `byte_size`，把局部字节当成整条
    // 缓冲的最新内容 ⇒ 恢复时静默丢失其余区段。这里钉住「唯一入口必须 fail-closed」。
    struct RangeProbe : BufferOwner
    {
        BufferContentRange      range;
        BufferContentWriteAuthority authority = BufferContentWriteAuthority::CpuManaged;

        RangeProbe() { buffer_kind = BufferKind::Unknown; }

        BufferContentRange GetContentRange() const noexcept override { return range; }
        BufferContentWriteAuthority GetContentWriteAuthority() const noexcept override { return authority; }
    };

    void TestContentRangeCoverageGate()
    {
        const uint32 whole[8] = {1, 2, 3, 4, 5, 6, 7, 8};

        // 38a：默认无证明 ⇒ 拒绝（与 CS-7 同一入口，防止有人另开旁路）。
        {
            RangeProbe bare;
            Check(!bare.CaptureContent(whole, sizeof(whole), 1),
                  "BO-38 未给出内容范围的载荷必须被拒（不得默认放行）");
            Check(bare.GetContentRange().exclusive == false,
                  "BO-38 默认范围证明必须是「无证明」");
        }

        // 38b：共享分配里的子段（偏移非 0）⇒ 拒绝。
        {
            RangeProbe shared;
            shared.range.offset    = 64;
            shared.range.byte_size = sizeof(whole);
            shared.range.exclusive = false;

            Check(!shared.CaptureContent(whole, sizeof(whole), 1),
                  "BO-38 偏移非 0 的子段不得声称是整条缓冲的全量内容");
        }

        // 38c：部分写入（提交字节数 < 逻辑全量）⇒ 拒绝。
        {
            RangeProbe partial;
            partial.range.offset    = 0;
            partial.range.byte_size = sizeof(whole);
            partial.range.exclusive = true;

            Check(!partial.CaptureContent(whole, sizeof(whole) - 4, 1),
                  "BO-38 只提交局部字节必须被拒（不得冒充全量内容）");
            Check(!partial.GetContentSource().HasLatestContent(),
                  "BO-38 被拒的局部捕获不得建立内容来源");
        }

        // 38d：超出逻辑全量同样拒绝（凭据不是越多越好）。
        {
            RangeProbe over;
            over.range.offset    = 0;
            over.range.byte_size = sizeof(whole);
            over.range.exclusive = true;

            Check(!over.CaptureContent(whole, sizeof(whole) + 4, 1),
                  "BO-38 提交字节多于逻辑内容必须被拒");
        }

        // 38e：拒绝不得破坏既有镜像；随后按全量重传仍可推进版本。
        {
            RangeProbe stable;
            stable.range.offset    = 0;
            stable.range.byte_size = sizeof(whole);
            stable.range.exclusive = true;

            Check(stable.CaptureContent(whole, sizeof(whole), 5),
                  "BO-38 整条独占分配的全量捕获必须成功");

            const uint32 next[8] = {9, 9, 9, 9, 9, 9, 9, 9};
            Check(!stable.CaptureContent(next, sizeof(next) - 4, 6),
                  "BO-38 部分重传必须被拒");
            Check(stable.GetContentSource().GetVersion() == 5 &&
                  stable.GetContentSource().HasLatestContent(),
                  "BO-38 被拒的捕获不得改变已记录的内容与版本");

            uint8 out[sizeof(whole)] = {};
            uint64 seen = 0;
            Check(stable.GetContentSource().CopyLatest(out, sizeof(out), 5, seen) &&
                  memcmp(out, whole, sizeof(whole)) == 0,
                  "BO-38 被拒后旧镜像必须仍可无损取出");

            Check(stable.CaptureContent(next, sizeof(next), 6),
                  "BO-38 全量重传必须成功推进版本");
            Check(stable.GetContentSource().GetVersion() == 6,
                  "BO-38 全量重传必须推进到新版本");
        }
    }

    // ── BO-39：内容写入权威门禁（未知写入不得声明无损）──────────────────────
    //
    // 反例形态：SSBO 等缓冲可被**着色器直接写**，引擎没有任何可观测回调。
    // 旧实现只要调用方递上字节就建立「可无损恢复」的镜像，之后卸载-恢复会
    // 静默回滚掉着色器写入。正确语义：没有显式声明「写入全部受管」的载荷，
    // 一律拒绝捕获（fail-closed），不靠调用方记得手工 InvalidateContent()。
    void TestContentWriteAuthorityGate()
    {
        const uint32 bytes[4] = {3, 1, 4, 1};

        // 39a：默认（未声明）必须按「可能被未知写入」处理。
        // 只覆盖范围证明、刻意不覆盖写入权威 —— 用来验证基类默认值就是最保守档。
        struct DefaultAuthorityProbe : BufferOwner
        {
            BufferContentRange range;

            DefaultAuthorityProbe() { buffer_kind = BufferKind::Unknown; }

            BufferContentRange GetContentRange() const noexcept override { return range; }
        };

        {
            DefaultAuthorityProbe bare;
            bare.range.offset    = 0;
            bare.range.byte_size = sizeof(bytes);
            bare.range.exclusive = true;      // 范围证明齐全，唯一缺的是写入权威

            Check(bare.GetContentWriteAuthority() ==
                  BufferContentWriteAuthority::ShaderWritable,
                  "BO-39 默认写入权威必须是 ShaderWritable（最保守）");
            Check(!bare.CaptureContent(bytes, sizeof(bytes), 1),
                  "BO-39 未声明受管写入的载荷即便范围齐全也必须被拒");
            Check(!bare.GetContentSource().HasLatestContent(),
                  "BO-39 被拒后不得建立内容来源");
        }

        // 39b：显式声明受管写入后才允许捕获。
        {
            RangeProbe managed;
            managed.range.offset    = 0;
            managed.range.byte_size = sizeof(bytes);
            managed.range.exclusive = true;
            managed.authority       = BufferContentWriteAuthority::CpuManaged;

            Check(managed.CaptureContent(bytes, sizeof(bytes), 1),
                  "BO-39 声明受管写入 + 全量范围证明必须可捕获");
            Check(managed.GetContentSource().HasLatestContent(),
                  "BO-39 捕获成功后必须报告有最新内容");
        }

        // 39c：着色器可写声明优先于范围证明（两者独立的门，谁不满足都拒）。
        {
            RangeProbe shader_writable;
            shader_writable.range.offset    = 0;
            shader_writable.range.byte_size = sizeof(bytes);
            shader_writable.range.exclusive = true;
            shader_writable.authority       = BufferContentWriteAuthority::ShaderWritable;

            Check(!shader_writable.CaptureContent(bytes, sizeof(bytes), 1),
                  "BO-39 着色器可写声明必须压过范围证明");
        }

        // 39d：真实类型的契约——索引/顶点属性受管；带 STORAGE 位的通用缓冲不受管。
        static_assert(std::is_same_v<decltype(((IndexBuffer *)nullptr)->GetContentWriteAuthority()),
                                     BufferContentWriteAuthority>,
                      "BO-39 写入权威必须有可查询的返回类型");
        Check(GetBufferContentWriteAuthorityName(BufferContentWriteAuthority::CpuManaged) != nullptr &&
              GetBufferContentWriteAuthorityName(BufferContentWriteAuthority::ShaderWritable) != nullptr,
              "BO-39 两个权威档位都必须有稳定名字（诊断可归因）");
    }
    // ── BO-37：多任务共享 staging 汇合与封口去重契约 ─────────────────────────
    void TestStagedGeometryJobConvergenceContract()
    {
        AnsiString gl_src;
        if (!ReadSource(OS_TEXT("src/Scene/geo/GeometryLoader.cpp"), gl_src))
        {
            Check(false, "BO-37 GeometryLoader.cpp 必须可读");
            return;
        }

        // 37a: 必须有子任务身份登记（禁止仅靠单个 int pending）
        Check(SegmentContains(gl_src, "struct StagedGeometryJob", "FinalizeStagedGeometryJob",
                              "subtasks") ||
              SegmentContains(gl_src, "struct StagedGeometryJob", "FinalizeStagedGeometryJob",
                              "task_ids"),
              "BO-37 StagedGeometryJob 必须登记子任务身份集合（禁止仅靠裸 pending）");

        // 37b: 必须有显式封口状态标记
        Check(SegmentContains(gl_src, "struct StagedGeometryJob", "FinalizeStagedGeometryJob",
                              "sealed"),
              "BO-37 StagedGeometryJob 必须有 sealed 封口状态标记");

        // 37c: OnStagedGeometryTaskDone 回调必须根据 task->task_id 核对已登记子任务
        Check(SegmentContains(gl_src, "OnStagedGeometryTaskDone", "FinalizeStagedGeometryJob",
                              "task->task_id"),
              "BO-37 回调必须按 task_id 核对已登记子任务");

        // 37d: 回调必须去重，禁止重复递减或虚假子任务冒充
        Check(SegmentContains(gl_src, "OnStagedGeometryTaskDone", "FinalizeStagedGeometryJob",
                              "already_settled") ||
              SegmentContains(gl_src, "OnStagedGeometryTaskDone", "FinalizeStagedGeometryJob",
                              "completed") ||
              SegmentContains(gl_src, "OnStagedGeometryTaskDone", "FinalizeStagedGeometryJob",
                              "settled"),
              "BO-37 回调必须具备状态去重防止重复扣减");

        // 37e: 必须在封口后且所有已登记子任务均终态时才允许 Finalize
        Check(SegmentContains(gl_src, "OnStagedGeometryTaskDone", "FinalizeStagedGeometryJob",
                              "job->sealed"),
              "BO-37 必须在 job 封口后才允许 Finalize");
    }

    // ── BO-38：Buffer 共享使用权益（C02 buffer-shares）───────────────────
    //
    // 份额回答的是「谁还在用」，不是「能不能销毁」：它只给全局退休加准入。
    // 行为面在生产的 `ResourceHolderRegistry<BufferTag>` 上判定；接线面钉住
    // BufferManager 的六个退休/释放入口都先看份额、几何 BM 路径确实持份额，
    // 以及 Primitive 的 IBO 比较改用带代际的托管句柄。
    void TestBufferHolderSharesContract()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 7), "BO-38 域必须登记成功");

        int         destroyed = 0;
        FakeBuffer *payload   = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle h  = Register(map, payload);
        Check(h.IsValid(), "BO-38 载荷必须登记成功");

        ResourceHolderRegistry<BufferTag> holders;
        ResourceHolderShare<BufferTag>    first, second;

        Check(holders.Count(h) == 0u, "BO-38 未发行时份额必须为 0（未接线的旧行为）");
        Check(holders.Acquire(h, first) == HolderAcquireStatus::Ok,
              "BO-38 第一份份额必须发行成功");
        Check(holders.Acquire(h, second) == HolderAcquireStatus::Ok,
              "BO-38 同一身份的份额必须可独立发行（不是全局单例）");
        Check(holders.Count(h) == 2u, "BO-38 在世份额数必须如实累加");

        Check(BufferRetirementBlockedByShares(&holders, h),
              "BO-38 有份额时全局退休准入必须被挡下");
        Check(!BufferRetirementBlockedByShares(nullptr, h),
              "BO-38 未挂注册表（旧行为）不得阻塞退休");

        Check(first.Release() == HolderReleaseStatus::Released,
              "BO-38 非最后一份归还只报告 Released，不得宣告身份已归零");
        Check(holders.Count(h) == 1u, "BO-38 归还一份后仍有在世份额");
        Check(BufferRetirementBlockedByShares(&holders, h),
              "BO-38 仍有份额 ⇒ 全局退休准入必须继续被挡下");

        Check(second.Release() == HolderReleaseStatus::ReleasedLast,
              "BO-38 最后一份归还必须报告 ReleasedLast");
        Check(holders.Count(h) == 0u, "BO-38 最后一份归还后份额归零");
        Check(!BufferRetirementBlockedByShares(&holders, h),
              "BO-38 份额归零后准入放开（是否销毁仍由退休环裁决）");
        Check(map.IsAlive(h), "BO-38 份额归零不等于身份失效（退休仍由管理器裁决）");
        Check(destroyed == 0, "BO-38 份额归零绝不等于销毁载荷");

        Check(holders.Count(BufferHandle()) == 0u, "BO-38 无效句柄不得有份额");

        AnsiString bm_hdr, bm_src, ctx_hdr, ctx_src, geo_src, gdb_hdr, prim_src;
        if (!ReadSource(OS_TEXT("inc/hgl/scene/module/BufferManager.h"), bm_hdr) ||
            !ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src) ||
            !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/GraphicsContext.h"), ctx_hdr) ||
            !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_src) ||
            !ReadSource(OS_TEXT("src/Scene/geo/VKGeometryData.cpp"), geo_src) ||
            !ReadSource(OS_TEXT("inc/hgl/scene/mesh/GeometryDataBuffer.h"), gdb_hdr) ||
            !ReadSource(OS_TEXT("src/Scene/mesh/Primitive.cpp"), prim_src))
        {
            Check(false, "BO-38 必须能读到 Buffer 份额接线源码（请从仓库根运行）");
            return;
        }

        Check(strstr(bm_hdr.c_str(), "SetBufferHolders(ResourceHolderRegistry<BufferTag> *holders)") != nullptr,
              "BO-38 BufferManager 必须能挂接份额注册表（非拥有）");
        Check(strstr(bm_hdr.c_str(), "bool AcquireBufferShare(") != nullptr
                  && strstr(bm_hdr.c_str(), "bool HasLiveBufferShares(") != nullptr,
              "BO-38 BufferManager 必须暴露发行与准入查询两个入口");
        Check(CountOccurrences(bm_src, "RequestBufferRetirement(") >= 4
                  && CountOccurrences(bm_src, "RetireWithCredential(") >= 4,
              "BO-38 六个入口必须共用同一权威链（不得各自判份额后丢弃请求）");
        Check(CountOccurrences(bm_src, "HasLiveBufferShares(handle)") >= 1,
              "BO-38 份额检查必须仍在执行器内（受理不等于可销毁）");

        Check(strstr(ctx_hdr.c_str(), "ResourceHolderRegistry<BufferTag> buffer_holders_;") != nullptr,
              "BO-38 份额注册表必须是上下文的寿命成员（不随模块析构）");
        Check(strstr(ctx_src.c_str(), "buffer_manager->SetBufferHolders(&buffer_holders_);") != nullptr,
              "BO-38 生产初始化必须把注册表挂接给 BufferManager");
        Check(strstr(ctx_src.c_str(), "buffer_holders_.EnableOwnerThreadGuard()") != nullptr,
              "BO-38b 生产注册表必须启用拥有者线程守卫（否则跨线程析构会直接改槽表，"
              "孤儿交接不可达；守卫的两个拒绝方向都是 fail-closed）");
        Check(strstr(ctx_src.c_str(), "buffer_slots_.PeekCloseBlockers(&resource_dependency_graph_)") != nullptr,
              "BO-38 Buffer 关闭普查必须把跨域依赖图纳入（仍只读、不改变任何状态）");

        Check(strstr(geo_src.c_str(), "AcquireBufferShare(ibo_handle,ibo_share)") != nullptr,
              "BO-38 几何 BM 路径必须在建出 IBO 后取得份额");
        Check(OrderedBefore(geo_src, "ibo_share.Release();", "if(buffer_manager && ibo_handle.IsValid())"),
              "BO-38 必须先归还份额再请求释放（次序颠倒会被自身份额挡下）");
        Check(strstr(geo_src.c_str(), "GetIBOHandle()const override{return ibo_handle;}") != nullptr,
              "BO-38 几何必须把托管句柄暴露出来（不由裸指针反推）");

        Check(strstr(gdb_hdr.c_str(), "BufferHandle        ibo_handle;") != nullptr,
              "BO-38 Primitive 侧必须持有托管 IBO 句柄");
        Check(strstr(gdb_hdr.c_str(), "CompareIBO(ibo_handle, ibo") != nullptr,
              "BO-38 比较必须走统一比较键（完整托管身份/非托管指针）");
        Check(strstr(prim_src.c_str(), "geom->GetIBOHandle()") != nullptr,
              "BO-38 构造 GeometryDataBuffer 时必须传入托管句柄");
        Check(strstr(prim_src.c_str(), "ibo_handle=geom->GetIBOHandle();") != nullptr,
              "BO-38 Update 刷新观察指针时必须同步刷新托管句柄");
    }

    // ── BO-39：本体身份与托管访问身份不得互换（c03k-association）───────────
    //
    // `BufferObjectTag` 与 `BufferTag` 只是编译期标签：两者 `ResourceKind` 同为
    // Buffer，运行时只能靠**域 + 槽位 + 代际**区分。因此「把两个句柄互相转换」
    // 或「用数字相等推断同一对象」都不成立；唯一合法的关联是经载荷
    // `GetObjectHandle()` 取得本体身份。
    void TestBodyManagedIdentitySeparation()
    {
        static_assert(!std::is_convertible_v<BufferHandle, BufferObjectHandle>,
                      "托管访问句柄与本体句柄不得隐式转换");
        static_assert(!std::is_convertible_v<BufferObjectHandle, BufferHandle>,
                      "本体句柄与托管访问句柄不得隐式转换");
        static_assert(ResourceKindOf<BufferTag>::value ==
                          ResourceKindOf<BufferObjectTag>::value,
                      "两个标签的 ResourceKind 同为 Buffer：kind 不能区分本体与托管");

        constexpr uint64 kManagedDomain = 0x3901ull;
        constexpr uint64 kObjectDomain  = 0x3902ull;

        BufferHandle::SlotRef slot;
        slot.index      = 7u;
        slot.generation = 3u;

        BufferObjectHandle::SlotRef body_slot;
        body_slot.index      = 7u;
        body_slot.generation = 3u;

        const BufferHandle managed = BufferHandle::Make(kManagedDomain, slot);
        const BufferObjectHandle body = BufferObjectHandle::Make(kObjectDomain, body_slot);

        Check(managed.IsValid() && body.IsValid(), "BO-39 两种身份都必须结构有效");

        // 同一槽位+代际：域不同 ⇒ 身份不同（不能按数值相等推断同一对象）。
        Check(ResourceRef::Of(managed) != ResourceRef::Of(body),
              "BO-39 同槽位不同域的本体/托管身份必须不同");

        // 「域+槽位+代际」才是运行时身份全部内容；标签不参与比较。
        const BufferObjectHandle body_same_domain = BufferObjectHandle::Make(kManagedDomain, body_slot);
        Check(ResourceRef::Of(managed) == ResourceRef::Of(body_same_domain),
              "BO-39 运行时身份只由域/槽位/代际决定，标签不提供额外区分");

        AnsiString owner_hdr;

        if (ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/BufferOwner.h"), owner_hdr))
        {
            Check(strstr(owner_hdr.c_str(), "BufferObjectHandle GetObjectHandle() const") != nullptr,
                  "BO-39 本体身份只能经载荷访问器取得");
            Check(strstr(owner_hdr.c_str(), "bool BindObjectHandle(") != nullptr,
                  "BO-39 本体身份由载荷在登记时绑定（不是另行分配第二身份）");
        }
        else
        {
            Check(false, "BO-39 必须能读到 BufferOwner 头文件（请从仓库根运行）");
        }
    }

    // ── BO-40：用途索引只能经访问租约取用（p8 防再发）────────────────────────
    void TestUseIndexAccessContract()
    {
        AnsiString attr_hdr, cmd_src, bm_src;

        if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/DeviceRuntimeState.h"), attr_hdr) ||
            !ReadSource(OS_TEXT("src/Render/Vulkan/VKCommandBuffer.cpp"), cmd_src) ||
            !ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), bm_src))
        {
            Check(false, "BO-40 索引相关源/头必须可读（请从仓库根运行）");
            return;
        }

        Check(CountOccurrences(attr_hdr, "ResourceUseIndexAccess AcquireUseIndex") == 2 &&
              strstr(attr_hdr.c_str(), "AcquireUseIndexForRetirement") != nullptr,
              "BO-40 设备必须只通过访问租约交出索引（准入 + 管理侧退休访问）");
        Check(CountOccurrences(attr_hdr, "ResourceUseIndexPin PinUseIndex") == 1,
              "BO-40 内部持有者必须经寿命引脚取得索引");
        Check(strstr(attr_hdr.c_str(), "ResourceUseIndexControl *") != nullptr &&
              strstr(attr_hdr.c_str(), "use_index_control") != nullptr,
              "BO-40 门与索引必须由私有控制块持有，不得暴露裸索引指针");
        Check(strstr(attr_hdr.c_str(), "ResourceUseIndex *                  use_index") == nullptr,
              "BO-40 不得恢复裸索引成员");
        Check(strstr(attr_hdr.c_str(), "ResourceUseIndexAccess AcquireUseIndex") != nullptr,
              "BO-40 索引入口必须返回 RAII 租约");

        Check(CountOccurrences(cmd_src, "AcquireUseIndex()") == 1,
              "BO-40 命令缓冲必须在 Begin 取得短期录制准入");
        Check(CountOccurrences(cmd_src, "PinUseIndex(") >= 1,
              "BO-40 命令缓冲必须另有寿命引脚用于绑定与解绑");
        Check(CountOccurrences(cmd_src, "attr->use_index") == 0,
              "BO-40 命令缓冲不得直接读裸索引指针");

        Check(CountOccurrences(bm_src, "AcquireBufferUseIndex()") >= 1,
              "BO-40 BufferManager 必须经租约取用索引");
        Check(CountOccurrences(bm_src, "GetBufferUseIndex") == 0,
              "BO-40 不得恢复返回裸指针的旧入口");
        Check(CountOccurrences(bm_src, "attr->use_index") == 0,
              "BO-40 BufferManager 不得直接读裸索引指针");
    }

    // ── BO-41：托管身份 → 本体身份的生产关联（c03-association-runtime）─────
    //
    // 两种句柄不是同一个身份，唯一合法的关联是「托管句柄 → 载荷 → 本体身份」。
    // 同址重建后旧本体身份不得解析成新载荷；没有本体身份时用途裁决必须是
    // Unknown（不得回退成「没有用途」）。
    void TestManagedToBodyAssociation()
    {
        BufferSlotMap map;
        Check(BindDeviceDomain(map, 7), "BO-41 域必须登记成功");

        int destroyed = 0;
        FakeBuffer *const payload = new FakeBuffer(BufferKind::Index, &destroyed);
        const BufferHandle managed = Register(map, payload);

        Check(managed.IsValid(), "BO-41 托管登记必须成功");

        // 本体身份在生产登记事务里建立，不由托管句柄推导。
        Check(payload->HasObjectIdentity(), "BO-41 登记后必须建立本体身份");

        const BufferObjectHandle body = payload->GetObjectHandle();
        Check(body.IsValid(), "BO-41 本体身份必须有效");
        Check(payload->GetHandle() == managed, "BO-41 载荷必须指回自己的托管句柄");
        Check(ResourceRef::Of(body) == payload->GetResourceIdentity(),
              "BO-41 用途身份必须就是本体身份的 128 位表示");
        Check(ResourceRef::Of(managed) != ResourceRef::Of(body),
              "BO-41 托管身份与本体身份不得折叠为同一身份");

        const ResourceIdentity old_identity = payload->GetResourceIdentity();
        const BufferObjectHandle old_body     = body;
        const void *const old_address         = payload;

        // 销毁旧载荷后在同址重建：本体身份必须换代。
        BufferOwner *handed = nullptr;
        Check(map.ReleaseSlotGuaranteed(managed, handed) ==
                  BufferSlotMap::ReleaseResult::Released,
              "BO-41 旧载荷必须可交回");
        BufferLifecycleAccess::Destroy(handed);

        int destroyed_second = 0;
        FakeBuffer *const rebuilt = new FakeBuffer(BufferKind::Index, &destroyed_second);
        const BufferHandle rebuilt_handle = Register(map, rebuilt);

        Check(rebuilt_handle.IsValid(), "BO-41 同址重建必须登记成功");
        Check(!(rebuilt_handle == managed), "BO-41 同址重建必须换代（旧托管句柄不得复用）");
        Check(!(rebuilt->GetObjectHandle() == old_body),
              "BO-41 同址重建必须是新的本体身份");
        Check(!(rebuilt->GetResourceIdentity() == old_identity),
              "BO-41 旧本体身份不得解析成新载荷");

        if (rebuilt == old_address)
            Check(true, "BO-41 已观察到真实的同址重建");

        // 没有本体身份 ⇒ 用途裁决必须 Unknown。
        {
            ResourceUseIndex index;
            UseIndexReport report;

            Check(index.Query(ResourceIdentity(), report) == UseIndexVerdict::Unknown,
                  "BO-41 无本体身份必须判 Unknown（不得当成没有用途）");
            Check(!index.DeclareFullCoverage(ResourceIdentity()),
                  "BO-41 无本体身份不得声明完整覆盖");
        }
    }

}//namespace

// L3-3a：GeometryBufferPool 子范围账目与几何归还契约（CPU/源码契约）。
void TestGeometryBufferPoolSuballocationAccountingContract()
{
    AnsiString pool_cpp, geo_data_cpp, range_cpp;

    if (!ReadSource(OS_TEXT("src/Scene/geo/GeometryBufferPool.cpp"), pool_cpp)
     || !ReadSource(OS_TEXT("src/Scene/geo/VKGeometryData.cpp"), geo_data_cpp)
     || !ReadSource(OS_TEXT("CMCore/src/Type/RangeAllocator.cpp"), range_cpp))
    {
        Check(false, "L3-3a GeometryBufferPool/RangeAllocator 源文件必须可读（从仓库根运行本测试）");
        return;
    }

    // ① 占用由通用分段层统一统计；上层不再保留容易分叉的镜像计数器。
    Check(CountOccurrences(pool_cpp, "vbo_data_chain.GetStats().allocated") >= 1 &&
          CountOccurrences(pool_cpp, "ibo_data_chain.GetStats().allocated") >= 1 &&
          CountOccurrences(pool_cpp, "vab_cur_size") == 0 &&
          CountOccurrences(pool_cpp, "ibo_cur_size") == 0,
          "L3-3a 通用区间层统一统计占用，DM 不再维护重复计数器");
    Check(SegmentContains(range_cpp, "bool RangeAllocator::Release(const RangeAllocation &allocation)",
                          "bool RangeAllocator::Release(const uint64 offset",
                          "active_allocations_.Delete(active_index, 1)") &&
          SegmentContains(range_cpp, "bool RangeAllocator::Release(const RangeAllocation &allocation)",
                          "bool RangeAllocator::Release(const uint64 offset",
                          "active.offset_ == target.offset_"),
          "L3-3a 下层归还必须校验活跃身份并恰好删除一项");
    Check(SegmentContains(range_cpp, "bool RangeAllocator::Release(const RangeAllocation &allocation)",
                          "bool RangeAllocator::Release(const uint64 offset",
                          "allocated_ -= target.size_"),
          "L3-3a 占用只在真实释放后扣减");

    // ② 子范围取得失败时不得发布「没有区间」的几何数据。
    Check(CountOccurrences(geo_data_cpp, "vab_allocation=_pool->AcquireVertexAttribBuffer(vc)") == 1 &&
          CountOccurrences(geo_data_cpp, "if(!vab_allocation.IsValid())") >= 1,
          "L3-3a GeometryBufferPool 无效或池满时不得解引用空管理器");
    Check(CountOccurrences(geo_data_cpp, "HasSubranges() const") >= 1,
          "L3-3a 必须提供「子范围是否完整」的判据");
    Check(SegmentContains(geo_data_cpp, "GeometryData *CreateGeometryData(GeometryBufferPool *pool",
                          "}//namespace hgl::scene",
                          "GeometryDataLifecycleAccess::Destroy(data);"),
          "L3-3a 子范围申请失败必须丢弃对象并返回 nullptr，不得发布半成品");
    Check(SegmentContains(geo_data_cpp, "int32_t             GetVertexOffset",
                          "GeometryBufferPool * GetGeometryBufferPool",
                          "vab_allocation.IsValid() ? static_cast<int32_t>(vab_allocation.GetOffset()) : 0"),
          "L3-3a GetVertexOffset 必须对无效句柄 fail-closed（返回 0）");
    Check(CountOccurrences(geo_data_cpp, "if(!pool || !vab_allocation.IsValid())") >= 1,
          "L3-3a CreateVertexAttribBuffer 必须先校验子范围已取得");

    // ③ 析构必须恰好归还一次，且把失败如实记录（不假装已归还）。
    Check(SegmentContains(geo_data_cpp, "~GeometryDataPool()",
                          "VertexAttribBuffer *CreateVertexAttribBuffer",
                          "if(ib_allocation.IsValid())") &&
          SegmentContains(geo_data_cpp, "~GeometryDataPool()",
                          "VertexAttribBuffer *CreateVertexAttribBuffer",
                          "                ib_allocation=RangeAllocation();"),
          "L3-3a IB 归还后必须置空，避免二次归还");
    Check(SegmentContains(geo_data_cpp, "~GeometryDataPool()",
                          "VertexAttribBuffer *CreateVertexAttribBuffer",
                          "IB 子范围归还未被受理"),
          "L3-3a 归还失败必须如实记录，不能静默当成已归还");
}

// L3-3c：池所有者关闭顺序与可重试状态。
void TestGeometryBufferPoolShutdownOrderContract()
{
    AnsiString geo_mgr_cpp, geo_mgr_hdr;

    if (!ReadSource(OS_TEXT("src/Scene/module/GeometryManager.cpp"), geo_mgr_cpp)
     || !ReadSource(OS_TEXT("inc/hgl/scene/module/GeometryManager.h"), geo_mgr_hdr))
    {
        Check(false, "L3-3c GeometryManager 源文件必须可读（从仓库根运行本测试）");
        return;
    }

    // ① 未证明安全 ⇒ 一个都不拆，并留下可查询的推迟状态。
    Check(SegmentContains(geo_mgr_cpp, "void GeometryManager::Release()",
                          "CollectRetiredRanges(UINT64_MAX)",
                          "release_deferred_ = true"),
          "L3-3c 静默未证明时必须标记推迟关闭，而不是静默返回");
    Check(SegmentContains(geo_mgr_cpp, "void GeometryManager::Release()",
                          "CollectRetiredRanges(UINT64_MAX)",
                          "retained_pools_   = "),
          "L3-3c 推迟时必须记录仍持有的池数量，供宿主判断是否需要重试");
    Check(CountOccurrences(geo_mgr_hdr, "bool IsReleaseDeferred() const") == 1 &&
          CountOccurrences(geo_mgr_hdr, "RetainedPoolCount() const") == 1,
          "L3-3c 必须暴露推迟状态查询（void Release 无法表达失败）");

    // ② 双轨几何表已删除：几何只由 GeometryAssetRegistry 拥有，本模块只剩共享池。
    Check(CountOccurrences(geo_mgr_cpp, "rm_geometry") == 0 &&
          CountOccurrences(geo_mgr_hdr, "rm_geometry") == 0,
          "L3-3c 双轨几何表必须删除（几何所有权唯一属 GeometryAssetRegistry）");
    Check(OrderedBefore(geo_mgr_cpp, "CollectRetiredRanges(UINT64_MAX);",
                        "geometry_buffer_pools.Clear();"),
          "L3-3c 静默证明后先收集挂起子范围，再销毁池");

    // ③ 成功关闭必须清掉推迟状态，避免宿主误判。
    Check(SegmentContains(geo_mgr_cpp, "geometry_buffer_pools.Clear();",
                          "uint32_t GeometryManager::CollectRetiredRanges",
                          "release_deferred_ = false"),
          "L3-3c 成功关闭必须清掉推迟状态");
}

// L3-3b：GeometryBufferPool 子范围的「完成后才复用」机制契约。
void TestGeometryBufferPoolDeferredRetirementContract()
{
    AnsiString pool_hdr, pool_cpp, geo_data_cpp, geo_mgr_cpp;

    if (!ReadSource(OS_TEXT("inc/hgl/scene/geo/GeometryBufferPool.h"), pool_hdr)
     || !ReadSource(OS_TEXT("src/Scene/geo/GeometryBufferPool.cpp"), pool_cpp)
     || !ReadSource(OS_TEXT("src/Scene/geo/VKGeometryData.cpp"), geo_data_cpp)
     || !ReadSource(OS_TEXT("src/Scene/module/GeometryManager.cpp"), geo_mgr_cpp))
    {
        Check(false, "L3-3b GeometryBufferPool 源文件必须可读（从仓库根运行本测试）");
        return;
    }

    Check(CountOccurrences(pool_hdr, "bool RetireIB(") == 1 &&
          CountOccurrences(pool_hdr, "bool RetireVertexAttribBuffer(") == 1 &&
          CountOccurrences(pool_hdr, "CollectRetiredRanges(") >= 1 &&
          CountOccurrences(pool_hdr, "RangeAllocation") >= 1,
          "L3-3b 必须提供「带证据阈值的退休 + 显式收集」入口，并以低层区间句柄作为标识");

    // 退休不得直接归还：挂进待回收表，只有收集入口在证据覆盖后才 Release。
    Check(SegmentContains(pool_cpp, "bool GeometryBufferPool::RetireIB",
                          "uint32_t GeometryBufferPool::CollectRetiredRanges",
                          "pending_ranges.Add("),
          "L3-3b RetireIB 必须挂入待回收表而不是立刻归还");
    Check(SegmentContains(pool_cpp, "bool GeometryBufferPool::RetireVertexAttribBuffer",
                          "uint32_t GeometryBufferPool::CollectRetiredRanges",
                          "pending_ranges.Add("),
          "L3-3b RetireVertexAttribBuffer 必须挂入待回收表而不是立刻归还");
    Check(SegmentContains(pool_cpp, "uint32_t GeometryBufferPool::CollectRetiredRanges",
                          "uint32_t GeometryBufferPool::PendingRangeCount",
                          "same_clock"),
          "L3-3b 队列身份不一致时不得放行待退休子范围");
    Check(SegmentContains(pool_cpp, "uint32_t GeometryBufferPool::CollectRetiredRanges",
                          "uint32_t GeometryBufferPool::PendingRangeCount",
                          "proven_epoch < pending.epoch"),
          "L3-3b 证明未覆盖时必须继续保留（不提前复用）");
    Check(SegmentContains(pool_cpp, "uint32_t GeometryBufferPool::CollectRetiredRanges",
                          "uint32_t GeometryBufferPool::PendingRangeCount",
                          "ReleaseIB(pending.allocation)"),
          "L3-3b 证明覆盖后必须经统一归还路径交回 allocator");

    // 几何数据：有阈值才推迟，没有阈值维持历史行为（不得悄悄改成永久挂起）。
    Check(SegmentContains(geo_data_cpp, "~GeometryDataPool()", "VertexAttribBuffer *CreateVertexAttribBuffer",
                          "(epoch != UINT64_MAX)"),
          "L3-3b 只有拿到证据阈值时才推迟归还");
    Check(CountOccurrences(geo_data_cpp, "pool->RetireIB(ib_allocation,epoch)") == 1 &&
          CountOccurrences(geo_data_cpp, "pool->RetireVertexAttribBuffer(vab_allocation,epoch)") == 1,
          "L3-3b 推迟路径必须把阈值传给 GeometryBufferPool");

    Check(SegmentContains(pool_cpp, "GeometryBufferPool::~GeometryBufferPool()",
                          "if (allocator)",
                          "CollectRetiredRanges(UINT64_MAX)"),
          "L3-3b 池销毁必须先把挂起子范围收干净（账目完整，不带出析构）");

    // 关闭：静默已证明后把挂起区间收干净，不留隐性泄漏。
    Check(SegmentContains(geo_mgr_cpp, "void GeometryManager::Release()",
                          "uint32_t GeometryManager::CollectRetiredRanges",
                          "CollectRetiredRanges(UINT64_MAX)"),
          "L3-3b GeometryManager 关闭必须在静默证明后收集所有挂起区间");

    // ── L3-3b（接线）：生产侧必须真的提供证据来源 ──────────────────────
    AnsiString runner_src;
    if (!ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"), runner_src))
    {
        Check(false, "L3-3b WorldRenderRunner.cpp 必须可读");
        return;
    }

    Check(CountOccurrences(pool_hdr, "SetRetireClockQueue(") == 1 &&
          CountOccurrences(pool_hdr, "GetRetireEpoch()const") == 1,
          "L3-3b GeometryBufferPool 必须能绑定退休时钟并按提交序号给出阈值");
    Check(SegmentContains(pool_cpp, "RangeAllocation GeometryBufferPool::AcquireIB",
                          "bool GeometryBufferPool::ReleaseIB",
                          "CollectRetiredRanges(retire_clock_queue->GetProvenCompletedSerial())"),
          "L3-3b 复用前必须按已证明水位线回收（IB）");
    Check(SegmentContains(pool_cpp, "RangeAllocation GeometryBufferPool::AcquireVertexAttribBuffer",
                              "bool GeometryBufferPool::ReleaseVertexAttribBuffer",
                          "CollectRetiredRanges(retire_clock_queue->GetProvenCompletedSerial())"),
          "L3-3b 复用前必须按已证明水位线回收（VertexAttribBuffer）");

    Check(SegmentContains(geo_data_cpp, "~GeometryDataPool()", "VertexAttribBuffer *CreateVertexAttribBuffer",
                          "epoch = pool->GetRetireEpoch()"),
          "L3-3b 阈值必须在销毁时刻取样（不早于最后一次可能引用）");
    Check(SegmentContains(geo_mgr_cpp, "void GeometryManager::SetRetireClockQueue",
                          "void GeometryManager::Release()",
                          "pool->SetRetireClockQueue(queue)"),
          "L3-3b 时钟绑定必须对现有池生效");
    Check(SegmentContains(geo_mgr_cpp, "void GeometryManager::PumpRetiredRanges",
                          "}//namespace hgl::scene",
                          "retire_clock_queue_->GetProvenCompletedSerial()"),
          "L3-3b 帧边界泵必须用已证明水位线");
    Check(SegmentContains(runner_src, "if (auto *geometry_manager = graphics->GetGeometryManager())",
                          "geometry_registry->SetRetireClockQueue(queue);",
                          "geometry_manager->SetRetireClockQueue(queue);"),
          "L3-3b 生产路径必须把渲染目标队列绑定为 GeometryBufferPool 退休时钟");
}

// L3-4a：Text 绘制必须为每张自有表提供用途证据。
void TestTextDrawUseContract()
{
    AnsiString text_src;

    if (!ReadSource(OS_TEXT("src/ecs/support/text/TextRenderPipeline.cpp"), text_src))
    {
        Check(false, "L3-4a TextRenderPipeline.cpp 必须可读（从仓库根运行本测试）");
        return;
    }

    const char *resources[] = {
        "Text:material_instance_addresses",
        "Text:font_atlas"
    };

    for (const char *what : resources)
    {
        Check(CountOccurrences(text_src, what) >= 1,
              "L3-4a Text 固定用途与纹理必须登记 Read 用途");
    }

    Check(CountOccurrences(text_src, "gen.range.BindBda(cmd, ::hgl::render::vulkan::ResourceUsage::Read,") >= 4,
          "L3-4a 文本四表切片必须全部经 Range 绑定接口登记 Read 用途");

    Check(CountOccurrences(text_src, "cmd->RecordResourceUse(key, ::hgl::render::vulkan::ResourceUsage::Read, lease)") == 1,
          "L3-4a Text 用途登记必须收敛在单一 helper（不得各自直写用途集合）");

    // c24a-texture-use-reg：缓冲与纹理两种来源共用同一个写入口 ⇒ 单一 helper 承载
    // 「身份判空 + fail-closed + 被拒即放弃」三件事，新增来源不必复刻语义。
    Check(SegmentContains(text_src, "bool RecordTextResourceUse",
                          "bool RecordTextBufferUse",
                          "IsUsableResourceIdentity(key)"),
          "L3-4a 无本体身份必须 fail-closed，不得跳过");
    Check(SegmentContains(text_src, "bool RecordTextTextureUse",
                          "bool RecordTextFixedDrawUses",
                          "MakeAttachmentResourceIdentity(texture)"),
          "c24a 纹理用途必须复用同一写入口（身份取纹理本体句柄）");
    Check(SegmentContains(text_src, "void TextRenderPipeline::RenderLayer(",
                          "TextRenderPipeline::GetOrCreateResources(",
                          "gen.range.BindBda(cmd, ::hgl::render::vulkan::ResourceUsage::Read,"),
          "L3-4a 文本四表必须经 Range 绑定接口登记用途");
    Check(SegmentContains(text_src, "void TextRenderPipeline::RenderLayer(",
                          "TextRenderPipeline::GetOrCreateResources(",
                          "RecordTextFixedDrawUses(cmd,"),
          "L3-4a 材质实例地址与字体纹理固定用途仍必须登记");

    // 登记必须早于 push 常量与 DrawMeshTasks（否则命令单元先被收口）。
    Check(OrderedBefore(text_src, "gen.range.BindBda(cmd, ::hgl::render::vulkan::ResourceUsage::Read,", "scene::PushRootAddresses("),
          "L3-4a Range 用途登记必须早于 PushRootAddresses");
    Check(OrderedBefore(text_src, "gen.range.BindBda(cmd, ::hgl::render::vulkan::ResourceUsage::Read,", "cmd->DrawMeshTasks(group_count)"),
          "L3-4a Range 用途登记必须早于 DrawMeshTasks");
    Check(CountOccurrences(text_src, "Range 用途登记失败，跳过本次绘制") == 1,
          "L3-4a 登记被拒必须放弃本字体层绘制");
}

// L3-4b：Text SSBO 扩容必须「先建后换」，旧表在静默证明前不销毁。
void TestTextSSBOResizeContract()
{
    AnsiString text_src;

    if (!ReadSource(OS_TEXT("src/ecs/support/text/TextRenderPipeline.cpp"), text_src))
    {
        Check(false, "L3-4b TextRenderPipeline.cpp 必须可读（从仓库根运行本测试）");
        return;
    }

    AnsiString pool_src;
    if (!ReadSource(OS_TEXT("src/Render/Vulkan/buffer/BufferRangePool.cpp"), pool_src))
    {
        Check(false, "L3-4b BufferRangePool.cpp 必须可读（从仓库根运行本测试）");
        return;
    }

    // ① 文本代际必须打包成单一 Range：一次申请、写、Commit 与 Abort 回滚。
    Check(CountOccurrences(text_src, "range_pool_.Acquire(total_bytes, \"Text.Generation\")") == 1,
          "L3-4b 整个文本代际必须一次申请一个 Generation Range");
    Check(OrderedBefore(text_src, "range_pool_.Acquire(total_bytes, \"Text.Generation\")",
                        "lease.Commit(new_handle)")
          && OrderedBefore(text_src, "range_pool_.Acquire(total_bytes, \"Text.Generation\")",
                           "lease.Abort()"),
          "L3-4b 候选必须全部写入成功后才 Commit，失败走 Abort 回滚");
    Check(CountOccurrences(text_src, "lease.Write(") >= 4,
          "L3-4b 三表与参数行必须写入同一 Range 的四个对齐切片");
    Check(!SegmentContains(text_src, "void TextRenderPipeline::ProcessInputs",
                           "void TextRenderPipeline::ClearChanges",
                           "resources->generation = next;") ||
          SegmentContains(text_src, "void TextRenderPipeline::ProcessInputs",
                          "void TextRenderPipeline::ClearChanges",
                          "lease.Commit(new_handle) && new_handle.IsValid()"),
          "L3-4b 已发布 Generation 只能在候选 Commit 成功后整代切换");

    // ② 旧代际由 BufferRangePool 按用途身份证据回收，不跨 wrapper 比水位。
    Check(CountOccurrences(pool_src, "BufferRangePoolCore::CollectInternal") >= 1
          && CountOccurrences(pool_src, "index->CloseIdentity(entry.identity)") >= 1
          && CountOccurrences(pool_src, "index->Query(entry.identity, report)") >= 1
          && CountOccurrences(pool_src, "report.fully_covered") >= 1
          && CountOccurrences(pool_src, "!report.coverage_lost") >= 1,
          "L3-text-watermark 回收必须按 ResourceUseIndex 身份证据判断");
    Check(CountOccurrences(pool_src, "BufferRangeWriteLease::~BufferRangeWriteLease") >= 1
          && CountOccurrences(pool_src, "BufferRangePoolCore::AbortBuilding") >= 1,
          "L3-4b 未提交候选析构必须自动回滚");
    Check(OrderedBefore(text_src, "range_pool_.Collect();", "for (auto& pair : inputs)"),
          "L3-4b 每帧开头回收已关闭 Range，避免退休区间无限挂起");
    Check(!SegmentContains(text_src, "void TextRenderPipeline::ProcessInputs",
                           "void TextRenderPipeline::ClearChanges",
                           "GetProvenCompletedSerial"),
          "Text Range 退休不得再使用当前帧槽的已证明完成水位");
    Check(CountOccurrences(text_src, "PrepareTextSSBO") == 0
          && CountOccurrences(text_src, "FlushRetiredSSBOs") == 0,
          "L3-4b 文本不得保留旧的逐表 SSBO 创建/手工回收实现");
}

// L3-4c：Text 资源 teardown 必须有完成证明，失败保留并可重试。
void TestTextTeardownContract()
{
    AnsiString text_src, text_hdr;

    if (!ReadSource(OS_TEXT("src/ecs/support/text/TextRenderPipeline.cpp"), text_src)
     || !ReadSource(OS_TEXT("inc/hgl/ecs/support/text/TextRenderPipeline.h"), text_hdr))
    {
        Check(false, "L3-4c Text 源文件必须可读（从仓库根运行本测试）");
        return;
    }

    Check(CountOccurrences(text_hdr, "void Shutdown()     override;") == 1 &&
          CountOccurrences(text_hdr, "IsTeardownDeferred()") == 1,
          "L3-4c 必须提供可重试的 Shutdown 与推迟状态查询");

    Check(SegmentContains(text_src, "void TextRenderPipeline::Shutdown()",
                          "TextRenderPipeline::~TextRenderPipeline()",
                          "device->IsQuiesceProven() || device->IsDeviceLost()"),
          "L3-4c 只有静默证明或设备丢失才允许拆除 GPU 资源");
    Check(SegmentContains(text_src, "void TextRenderPipeline::Shutdown()",
                          "TextRenderPipeline::~TextRenderPipeline()",
                          "teardown_deferred_ = true;"),
          "L3-4c 缺少证明时必须标记推迟，不得照样拆除");
    Check(SegmentContains(text_src, "TextRenderPipeline::~TextRenderPipeline()",
                          "bool TextRenderPipeline::TeardownResources",
                          "teardown deferred; leak reported, not silently dropped"),
          "L3-4c 析构必须如实报告残留，不得静默释放");

    Check(SegmentContains(text_src, "bool TextRenderPipeline::TeardownResources",
                          "const AnsiString TextRenderPipeline::kName",
                          "if (!force && !resources_by_font.empty())"),
          "L3-4c 拆除函数必须在缺少证明时拒绝（force 才放行）");

    // 析构不得在未证明时继续拆除：报告后立即返回。
    Check(SegmentContains(text_src, "TextRenderPipeline::~TextRenderPipeline()",
                          "bool TextRenderPipeline::TeardownResources",
                          "return;"),
          "L3-4c 推迟关闭时析构必须停止后续拆除");
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferHandleLifecycle"));

    TestBufferKindDiscriminator();
    TestBufferContentSourceContract();
    TestUniqueOwnershipAndRoundTrip();
    TestFailureLeavesNoHalfRegistration();
    TestBorrowBlocksAdmittedClose();
    TestDeferredUsesThenDrain();
    TestStaleHandleRejected();
    TestWrongKindRejected();
    TestDeviceGenerationInvalidates();
    TestSharedIboDestroyedExactlyOnce();
    TestReleaseBeforeReturnIsDeferred();
    TestTransferCapabilityContract();
    TestBufferUploadEvidenceContract();
    TestBufferRetireContract();
    TestBufferHolderSharesContract();
    TestBodyManagedIdentitySeparation();
    TestManagedToBodyAssociation();
    TestBindingIdentityFollowsLivenessToken();
    TestFactoryPurityContract();
    TestSelfValidatingAccessValues();
    TestProductionTransactionBindsIdentity();
    TestObjectIdentityRegistryContract();
    TestViewAccessContract();
    TestVertexAttribBufferFamilyContract();
    TestDeviceFamilyContract();
    TestDeviceAccessContract();
    TestDeviceGenericFactoryContract();
    TestRegisterExternalBufferContract();
    TestIndirectBufferAccessContract();
    TestManagedBufferRebuildContract();
    TestManagedBufferShutdownContract();
    TestConsumerMigrationContract();
    TestConsumerAssetContract();
    TestConsumerAuditResiduals();
    TestDecoupleRetirementContract();
    TestDecoupleFactoriesContract();
    TestDecoupleAccessContract();
    TestBufferRefsIntegrationContract();
    TestIndirectDrawUseContract();
    TestComputeUseContract();
    TestModelIndirectUseContract();
    TestShadowUseContract();
    TestUseIndexAccessContract();
    TestOffscreenUseConvergeContract();
    TestChokeCoverageContract();
    TestGeometryBufferPoolSuballocationAccountingContract();
    TestGeometryBufferPoolDeferredRetirementContract();
    TestGeometryBufferPoolShutdownOrderContract();
    TestTextDrawUseContract();
    TestTextSSBOResizeContract();
    TestTextTeardownContract();
    TestStagedGeometryJobConvergenceContract();
    TestContentRangeCoverageGate();
    TestContentWriteAuthorityGate();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestBufferHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestBufferHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}
