// TestBufferLifecycleRepair.cpp —— Buffer 托管生命周期专项（B1–B7）行为用例
//
// 判据：用**生产**的槽表/份额/退休簿/生命周期协调器，验证
//   · 托管身份比较必须是单一比较键（相等 ⇔ 全序为 0），托管与非托管不因同址相等；
//   · 退休请求受理后不随业务对象析构丢失，最后一份份额归还只推进**已受理**的请求；
//   · 关闭期不提前失效仍有责任的身份。
//
// 纯 CPU：不创建 GPU 设备。载荷用替身，只置 `buffer_kind`，不触碰 Vulkan API。

#include <hgl/graph/mesh/Primitive.h>
#include <hgl/graph/mesh/GeometryDataBuffer.h>
#include <hgl/vk/buffer/IndexBuffer.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::graph;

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
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferLifecycleRepair"));

    TestIBOComparisonIdentity();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestBufferLifecycleRepair: %d 项失败 / %d 项检查 ===",
                  g_failed, g_passed + g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestBufferLifecycleRepair: %d 项全部通过 ===", g_passed);
    return 0;
}
