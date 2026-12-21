// TestModelTemplateHandleLifecycle.cpp —— P2-3：模型模板行号 ABA 的代际防护
//
// 为什么这条单独成测：模板行号是**池行**，归还后会被下一个模板复用。旧实体若还
// 拿着旧行号，GPU 展开会把它画成**别人的模型** —— 不报错、不崩溃，只是画错。
// 句柄化把「行号」降级为「解析结果」，失效后解析为 0，消费方据此跳过。
//
// 判据分三类：
//   1) 结构契约（编译期）：组件的权威身份是 `ModelTemplateHandle`；
//   2) 组件语义（运行期）：旧语义行号路径逐字不变；有句柄但无注册表时 fail-closed；
//   3) ABA 机制（运行期）：同一行号被重新发号后，旧句柄必须解析失败。
//
// 运行：`TestModelTemplateHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/module/GraphModuleManager.h>
#include <hgl/scene/vulkan/assets/ModelTemplateManager.h>
#include <hgl/render/vulkan/buffer/ActiveRowPool.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>
using namespace hgl::render;
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    constexpr uint32_t kInvalid = scene::ssbo::kInvalidModelTemplateID;

    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestModelTemplateHandleLifecycle 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── 1. 结构契约（编译期）─────────────────────────────────────────────
    static_assert(std::is_same_v<decltype(((const GPUModelRefComponent *)nullptr)->GetTemplateHandle()),
                                 ModelTemplateHandle>,
                  "P2-3 模板的权威身份必须是 ModelTemplateHandle");

    static_assert(!std::is_pointer_v<decltype(((const GPUModelRefComponent *)nullptr)->GetTemplateHandle())>,
                  "P2-3 模板身份不得是裸指针");

    static_assert(std::is_same_v<decltype(((const GPUModelRefComponent *)nullptr)->GetTemplateID()),
                                 uint32_t>,
                  "P2-3 GetTemplateID 仍是行号读取入口（解析结果）");

    static_assert(ModelTemplateHandle::Kind == ResourceKind::ModelTemplate,
                  "P2-3 ModelTemplateHandle 的 kind 必须是 ModelTemplate");

    // ── 2. 组件语义 ──────────────────────────────────────────────────────
    void TestLegacyPathUnchanged()
    {
        // 无 owner/context ⇒ 只能退到旧语义行号（测试/离屏装配的既有用法）。
        GPUModelRefComponent ref;

        Check(kInvalid == ref.GetTemplateID(), "P2-3 未绑定必须是 0（kInvalidModelTemplateID）");
        Check(!ref.GetTemplateHandle().IsValid(), "P2-3 未绑定时句柄必须无效");

        ref.SetTemplateBinding(7u);
        Check(7u == ref.GetTemplateID(), "P2-3 旧语义行号必须原样可读（与改造前一致）");
        Check(!ref.GetTemplateHandle().IsValid(), "P2-3 旧语义路径不得凭空造出句柄");

        ref.SetTemplateBinding(9u, true);
        Check(9u == ref.GetTemplateID(), "P2-3 换行号必须生效");
        Check(ref.IsAutomaticallyNormalized(), "P2-3 automatic 标志必须保存");

        ref.SetTemplateBinding(0u);
        Check(kInvalid == ref.GetTemplateID(), "P2-3 解绑后必须回到 0");
    }

    void TestHandleWithoutRegistryFailsClosed()
    {
        GPUModelRefComponent ref;

        const ModelTemplateHandle handle = ModelTemplateHandle::Make(0x7FFFFFFF, ModelTemplateHandle::SlotRef{1, 3});
        ref.SetTemplateBindingHandle(handle);

        Check(ref.GetTemplateHandle() == handle, "P2-3 显式句柄必须原样保存");

        // 关键判据：拿不到注册表 ⇒ 无法证明行号仍归本模板 ⇒ 必须返回 0。
        // 若这里返回了行号，说明实现里回退到了某个缓存值（ABA 风险回来了）。
        Check(kInvalid == ref.GetTemplateID(),
              "P2-3 无注册表可解析时必须返回 kInvalidModelTemplateID（fail-closed）");
    }

    void TestDetachClearsIdentity()
    {
        GPUModelRefComponent ref;
        ref.SetTemplateBindingHandle(ModelTemplateHandle::Make(0x7FFFFFFF, ModelTemplateHandle::SlotRef{2, 4}));

        ref.OnDetach();

        Check(!ref.GetTemplateHandle().IsValid(), "P2-3 卸载后句柄必须清空");
        Check(kInvalid == ref.GetTemplateID(), "P2-3 卸载后不得再报出模板行号");
    }

    // ── 3. ABA 机制（注册表所用的同一套槽表语义）─────────────────────────
    void TestReissuedRowInvalidatesOldHandle()
    {
        struct RowSlot { uint32_t row = 0; };

        GenerationalSlotMap<ModelTemplateTag, RowSlot> slots;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        slots.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));
        RowSlot slot_a, slot_b;

        slot_a.row = 5;
        const ModelTemplateHandle first = slots.Acquire(&slot_a);
        Check(first.IsValid(), "P2-3 首次发号必须得到有效句柄");

        slots.Release(first);

        // 行 5 被归还后重新分配给另一个模板 —— 这正是 ABA 场景。
        slot_b.row = 5;
        const ModelTemplateHandle second = slots.Acquire(&slot_b);

        Check(second.Index() == first.Index(), "P2-3 复用必须是同一槽位（否则本用例失去判据）");
        Check(second != first, "P2-3 复用后必须产生不同句柄（代际已变）");
        Check(nullptr == slots.PeekForDiagnostics(first), "P2-3 旧句柄解析必须失败（不得命中新模板）");
        Check(slots.PeekForDiagnostics(second) == &slot_b, "P2-3 新句柄必须解析到新模板");
    }

    // ── 4. 真实退休链路（缺陷 1）：身份必须在退休受理时立即失效 ──────────
    // 真实注册表 + 真实 RetireModelTemplate / 收割 / 复用全链路。旧句柄必须在
    // 「退休受理」时立即失效（而非等到行号被复用），否则构成行号 ABA。
    void TestRetireInvalidatesIdentityAcrossReuse()
    {
        scene::GraphModuleManager mgr;
        auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
        Check(registry && registry->InitializeHostBackedForTest(),
            "P0-1 host-backed 注册表无设备可初始化");
        if (!registry)
            return;

        auto *templates = registry->GetPool(scene::GlobalSSBOType::ModelTemplatePool);
        auto *parts = registry->GetPool(scene::GlobalSSBOType::ModelPartPool);
        const void *owner = reinterpret_cast<const void *>(0x1234);
        const uint64_t ready_epoch = 100;

        const uint32_t tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t p0 = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
        const uint32_t p1 = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
        Check(tid != kInvalid && p0 != kInvalid && p1 == p0 + 1, "P0-1 行已登记");

        scene::ssbo::ModelTemplateRow row{};
        row.part_offset = p0;
        row.part_count = 2;
        Check(registry->Write(scene::GlobalSSBOType::ModelTemplatePool, tid, row),
            "P0-1 模板行已写入");

        const ModelTemplateHandle old_handle = registry->GetModelTemplateHandle(tid);
        Check(old_handle.IsValid() && registry->ResolveModelTemplateID(old_handle) == tid,
            "P0-1 存活句柄解析到本行");

        Check(scene::ModelTemplateManager::RetireModelTemplate(registry, tid, ready_epoch, owner),
            "P0-1 退休受理成功");

        // 缺陷 A 红点：退休受理即须失效身份（当前实现绕过 ReleaseID，旧句柄仍可解析）。
        Check(registry->ResolveModelTemplateID(old_handle) == kInvalid,
            "P0-1 退休后旧句柄必须立即停止解析（身份已失效）");
        Check(!registry->GetModelTemplateHandle(tid).IsValid(),
            "P0-1 已退休行不得再有存活身份");
        // 行仍在（延迟退休，未到期不回收）。
        Check(templates->IsActive(tid) && templates->IsPendingRelease(tid),
            "P0-1 收割前行仍存活且处于 pending");
        Check(parts->IsPendingRelease(p0) && parts->IsPendingRelease(p1),
            "P0-1 两个部件行均 pending");

        // owner / epoch 隔离：错 owner 或未到期都不得回收。
        Check(templates->CollectRecyclable(UINT64_MAX, nullptr,
                reinterpret_cast<const void *>(0x9999)) == 0,
            "P0-1 错 owner 不回收");
        Check(templates->CollectRecyclable(ready_epoch - 1, nullptr, owner) == 0,
            "P0-1 未到期不回收");

        // 到期收割：模板 1 行 + 部件 2 行。
        Check(templates->CollectRecyclable(ready_epoch, nullptr, owner) == 1,
            "P0-1 到期收割模板行");
        Check(parts->CollectRecyclable(ready_epoch, nullptr, owner) == 2,
            "P0-1 到期收割两个部件行");
        Check(!templates->IsActive(tid), "P0-1 收割后模板行失活");

        // FIFO 复用同行号：新身份必须与旧身份不同，旧句柄仍不得解析（ABA）。
        const uint32_t tid2 = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        Check(tid2 == tid, "P0-1 收割后的行号被复用（FIFO）");
        const ModelTemplateHandle new_handle = registry->GetModelTemplateHandle(tid2);
        Check(new_handle.IsValid() && new_handle != old_handle,
            "P0-1 复用身份必须不同于退休身份");
        Check(registry->ResolveModelTemplateID(old_handle) == kInvalid,
            "P0-1 旧句柄不得解析到复用行（ABA）");
        Check(registry->ResolveModelTemplateID(new_handle) == tid2,
            "P0-1 新句柄解析到复用行");
    }

    // ── 5. 退休原子性（缺陷 1）：任何拒绝都不得留下部分退休中间态 ─────────
    void TestRetireIsAllOrNothing()
    {
        scene::GraphModuleManager mgr;
        auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
        // 部件池预留 3 行（0/1/2），使「非 0 但预留」的部件行可被构造。
        Check(registry && registry->InitializeHostBackedForTest(3),
            "P0-1b host-backed 注册表无设备可初始化");
        if (!registry)
            return;

        auto *templates = registry->GetPool(scene::GlobalSSBOType::ModelTemplatePool);
        auto *parts = registry->GetPool(scene::GlobalSSBOType::ModelPartPool);
        const void *owner = reinterpret_cast<const void *>(0x2345);
        const uint64_t epoch = 50;

        // 预留部件行：part_offset=1（预留但非 0），区间 [1,3) 全为预留行。
        const uint32_t reserved_tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        scene::ssbo::ModelTemplateRow reserved_row{};
        reserved_row.part_offset = 1;
        reserved_row.part_count = 2;
        registry->Write(scene::GlobalSSBOType::ModelTemplatePool, reserved_tid, reserved_row);
        const ModelTemplateHandle reserved_handle = registry->GetModelTemplateHandle(reserved_tid);
        Check(!scene::ModelTemplateManager::RetireModelTemplate(registry, reserved_tid, epoch, owner),
            "P0-1b 预留部件行必须被拒绝");
        Check(!parts->IsPendingRelease(1) && !parts->IsPendingRelease(2),
            "P0-1b 预留行拒绝不得部分退休部件");
        Check(!templates->IsPendingRelease(reserved_tid),
            "P0-1b 预留行拒绝不得退休模板");
        Check(registry->ResolveModelTemplateID(reserved_handle) == reserved_tid,
            "P0-1b 被拒绝的模板身份必须完好");

        // 无效部件：part_count 超出已登记部件（区间内存在 inactive 行）。
        const uint32_t bad_tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t good_part = registry->Acquire(scene::GlobalSSBOType::ModelPartPool); // 首个非预留行=3
        scene::ssbo::ModelTemplateRow bad_row{};
        bad_row.part_offset = good_part;
        bad_row.part_count = 2; // good_part+1 未登记 ⇒ inactive
        registry->Write(scene::GlobalSSBOType::ModelTemplatePool, bad_tid, bad_row);
        Check(!scene::ModelTemplateManager::RetireModelTemplate(registry, bad_tid, epoch, owner),
            "P0-1b inactive 部件行必须被拒绝");
        Check(!parts->IsPendingRelease(good_part),
            "P0-1b 后续部件 inactive 时不得部分退休");
        Check(!templates->IsPendingRelease(bad_tid), "P0-1b 无效部件不得退休模板");

        // 正常退休 + 重复退休：第二次必须整体拒绝，不产生重复 pending。
        const uint32_t ok_tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t q0 = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
        const uint32_t q1 = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
        scene::ssbo::ModelTemplateRow ok_row{};
        ok_row.part_offset = q0;
        ok_row.part_count = 2;
        registry->Write(scene::GlobalSSBOType::ModelTemplatePool, ok_tid, ok_row);
        Check(scene::ModelTemplateManager::RetireModelTemplate(registry, ok_tid, epoch, owner),
            "P0-1b 合法退休受理成功");
        const uint32_t pending_before = templates->GetPendingReleaseCount();
        Check(!scene::ModelTemplateManager::RetireModelTemplate(registry, ok_tid, epoch, owner),
            "P0-1b 重复退休必须被拒绝");
        Check(templates->GetPendingReleaseCount() == pending_before,
            "P0-1b 重复退休不得新增 pending 行");
        Check(q1 == q0 + 1, "P0-1b 部件行连续");
    }
}//namespace

// ── 6. 有界退休泵的前提（rh7-template-retire）：回收只认水位线 ─────────
// 每帧泵在「未静默」态用 GetProvenCompletedSerial() 作为 completed 去收行，
// 因此行池必须满足两条：无凭据（0）一行都不收；有限水位线追平即收，
// 不需要 GPU 整体静默。同时，无时钟时退化的 pin（UINT64_MAX）在任何
// 有限水位线面前都不得松动 —— 否则等于凭空造凭据。
static void TestBoundedPumpHonoursProvenWatermark()
{
    scene::GraphModuleManager mgr;
    auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
    Check(registry && registry->InitializeHostBackedForTest(),
        "P0-2 host-backed 注册表无设备可初始化");
    if (!registry)
        return;

    auto *templates = registry->GetPool(scene::GlobalSSBOType::ModelTemplatePool);
    auto *parts = registry->GetPool(scene::GlobalSSBOType::ModelPartPool);
    const void *owner = reinterpret_cast<const void *>(0x3456);
    constexpr uint64_t ready_epoch = 100;

    const uint32_t tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
    const uint32_t p0 = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
    const uint32_t p1 = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
    scene::ssbo::ModelTemplateRow row{};
    row.part_offset = p0;
    row.part_count = 2;
    Check(tid != kInvalid && p1 == p0 + 1 && registry->Write(scene::GlobalSSBOType::ModelTemplatePool, tid, row),
        "P0-2 模板与两个部件行已登记");
    Check(scene::ModelTemplateManager::RetireModelTemplate(registry, tid, ready_epoch, owner),
        "P0-2 有限阈值退休受理成功");

    // 无凭据（水位线 0）⇒ 一行都不许收，行仍 pending。
    Check(templates->CollectRecyclable(0ull, nullptr, owner) == 0,
        "P0-2 水位线 0 不得回收模板行");
    Check(parts->CollectRecyclable(0ull, nullptr, owner) == 0,
        "P0-2 水位线 0 不得回收部件行");
    Check(templates->IsPendingRelease(tid) && parts->IsPendingRelease(p0) && parts->IsPendingRelease(p1),
        "P0-2 无凭据时行仍处 pending");
    Check(templates->CollectRecyclable(ready_epoch - 1ull, nullptr, owner) == 0,
        "P0-2 水位线未追平不回收");

    // 有限水位线追平即回收：这正是「不必等静默」的有界泵语义。
    Check(templates->CollectRecyclable(ready_epoch, nullptr, owner) == 1,
        "P0-2 水位线追平收割模板行（无需 GPU 静默）");
    Check(parts->CollectRecyclable(ready_epoch, nullptr, owner) == 2,
        "P0-2 水位线追平收割两个部件行");
    Check(!templates->IsActive(tid), "P0-2 收割后模板行失活");

    // 没有时钟源时阈值退化为 pin（UINT64_MAX）：任何有限水位线都不得松动它。
    const uint32_t pinned_tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
    const uint32_t pinned_p0 = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
    const uint32_t pinned_p1 = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
    scene::ssbo::ModelTemplateRow pinned_row{};
    pinned_row.part_offset = pinned_p0;
    pinned_row.part_count = 2;
    Check(pinned_tid == tid && pinned_p1 == pinned_p0 + 1
      && registry->Write(scene::GlobalSSBOType::ModelTemplatePool, pinned_tid, pinned_row)
      && scene::ModelTemplateManager::RetireModelTemplate(registry, pinned_tid, UINT64_MAX, owner),
        "P0-2 无凭据退休行已受理（pin）");
    Check(templates->CollectRecyclable(ready_epoch, nullptr, owner) == 0
      && parts->CollectRecyclable(ready_epoch, nullptr, owner) == 0,
        "P0-2 pin 行不得被有限水位线回收");
    Check(templates->CollectRecyclable(UINT64_MAX, nullptr, owner) == 1
      && parts->CollectRecyclable(UINT64_MAX, nullptr, owner) == 2,
        "P0-2 pin 行只在静默清场时回收");
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestModelTemplateHandleLifecycle"));

    TestLegacyPathUnchanged();
    TestHandleWithoutRegistryFailsClosed();
    TestDetachClearsIdentity();
    TestReissuedRowInvalidatesOldHandle();
    TestRetireInvalidatesIdentityAcrossReuse();
    TestRetireIsAllOrNothing();
    TestBoundedPumpHonoursProvenWatermark();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestModelTemplateHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestModelTemplateHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}
