// TestSmartWeakRebind.cpp —— hgl 弱引用「改绑 / 清空」的计数语义（纯 CPU，只用 CMCore 头）
//
// 钉住的缺陷：`CMCore/inc/hgl/type/Smart.h` 的 `_Smart::inc_ref_weak` 在替换旧目标时
// 调用了**强引用**释放 `unref()`，而正确的对偶是 `unref_weak()`。
// 实测后果（复现方法与输出见 doc/resource-handle-r4-correction.md §2.4.2）：
//   ① 仍被 SharedPtr 强持有的对象被提前析构，get()/valid() 同时变成「已失效」；
//   ② 旧目标的弱计数永不回落，控制块停在 count==0 / weak>=1，直到进程结束都不释放；
//   ③ 原 owner 之后析构时把 count 从 0 减成 -1，不再触发 Delete；
//   ④ 若场上还有别的强引用，弱引用者一析构就把控制块 delete 掉，其余强引用者
//      随即对已释放内存做原子减法（堆破坏）。
//
// 这些路径在生产里是日常操作，不是边角：
//   `ArrayView::Bind` / `ArrayView`、`StructView` 移动赋值里的 `SetBuffer(nullptr)` /
//   `BufferView::MoveFrom` / `GenerationalSlotMap::BindReleaseContext(nullptr)`
//   都走 `WeakPtr::operator=`，也就是本文件覆盖的形态。
//
// 断言刻意写成「红→绿」判据：修复前必须失败、修复后必须通过，并且**不依赖崩溃**来
// 暴露问题——上面四种形态在没修的版本上表现为静默计数错误与提前析构，能跑完再汇总。
//
// 运行：`TestSmartWeakRebind`，退出码 0 = 全部通过。

#include <hgl/type/Smart.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestSmartWeakRebind 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    /// 生存可观测的目标：析构次数就是「对象有没有被提前销毁」的直接证据。
    struct Tracked
    {
        int  tag = 0;
        static int alive;

        explicit Tracked(int t = 0) : tag(t) { ++alive; }
        ~Tracked() { --alive; }
    };

    int Tracked::alive = 0;

    /**
     * 弱计数探针。
     *
     * `sd` 在 `_Smart` 里是 protected，而 `RefCount::weak` 是公开成员，所以派生一层就能
     * 读到自己那块控制计的弱计数；除只读探针外行为与 `WeakPtr` 完全一致。
     * 用它当「留在旧目标上的见证者」，就能在改绑之后仍然看见旧块的计数。
     */
    template<typename T> class WeakView:public WeakPtr<T>
    {
    public:

        typedef WeakPtr<T> Base;

        // 派生类一旦声明自己的拷贝/移动赋值就会隐藏基类的全部 operator= 重载，
        // 这里显式取回 WeakPtr 的改绑入口（被测语义正是它们）。
        using Base::operator=;

        WeakView(){ Base::sd = nullptr; }
        explicit WeakView(const SharedPtr<T> &sp){ Base::sd = nullptr; Base::operator=(sp); }

        /// 所绑控制块的弱引用数（未绑定返回 -1）。
        int WeakRefs() const
        {
            return Base::sd ? static_cast<int>(Base::sd->weak.load(std::memory_order_acquire)) : -1;
        }

        /// 控制块地址，只用来判断「是不是同一块」，绝不解引用。
        void *Block() const { return static_cast<void *>(Base::sd); }
    };

    // ── W1：首次绑定 ────────────────────────────────────────────────────
    // 这一步在当前版本里就是对的；留着是为了证明后面的失败不是「弱引用一开始就坏」。
    void TestFirstBind()
    {
        Tracked::alive = 0;

        SharedPtr<Tracked> owner(new Tracked(1));
        const Tracked *raw = owner.get();
        WeakView<Tracked> v(owner);

        Check(1 == Tracked::alive,            "W1 首次绑定不得增删对象");
        Check(raw == v.get(),                 "W1 弱引用应看到同一对象");
        Check(1 == static_cast<int>(v.use_count()), "W1 弱引用不得增加强计数");
        Check(1 == v.WeakRefs(),              "W1 首次绑定应恰好 +1 弱计数");
        Check(raw == v.lock().get(),          "W1 首次绑定后 lock 必须能升级");
    }

    // ── W2：改绑到另一个目标（核心红用例）───────────────────────────────
    // 生产形态：`ArrayView::Bind` 把已绑定的弱引用指向另一块 buffer；
    //          `BufferView::MoveFrom` 用别的 view 覆盖活弱引用。
    void TestRebindToAnotherTarget()
    {
        Tracked::alive = 0;

        SharedPtr<Tracked> a(new Tracked(1));
        SharedPtr<Tracked> b(new Tracked(2));
        const Tracked *raw_a = a.get();
        const Tracked *raw_b = b.get();

        WeakView<Tracked> v(a);           // A: strong=1 weak=1
        WeakView<Tracked> witness(a);     // A: weak=2，留在 A 块上观测

        v = WeakPtr<Tracked>(b);          // ← 改绑

        Check(2 == Tracked::alive,                    "W2 A 仍被强持有，改绑弱引用不得销毁 A");
        Check(raw_a == a.get(),                       "W2 改绑后原 owner 的 get() 必须仍指向 A");
        Check(1 == static_cast<int>(a.use_count()),    "W2 改绑不得减少 A 的强计数（离开旧目标应走 unref_weak）");
        Check(1 == witness.WeakRefs(),                 "W2 改绑后 A 的弱计数必须回落到只剩见证者");
        Check(witness.valid(),                         "W2 在世目标不得因别人的改绑而报告失效");
        Check(raw_b == v.get(),                        "W2 新目标必须可解析");
        Check(1 == v.WeakRefs(),                       "W2 新目标应恰好 +1 弱计数");
    }

    // ── W3：清空（生产里的 SetBuffer(nullptr) / BindReleaseContext(nullptr)）──
    void TestClearToNull()
    {
        Tracked::alive = 0;

        SharedPtr<Tracked> a(new Tracked(1));
        const Tracked *raw_a = a.get();

        WeakView<Tracked> v(a);
        WeakView<Tracked> witness(a);

        v = WeakPtr<Tracked>();           // ← 清空

        Check(1 == Tracked::alive,                    "W3 清空弱引用不得销毁仍被强持有的对象");
        Check(raw_a == a.get(),                       "W3 清空后 owner 仍须可解析");
        Check(1 == static_cast<int>(a.use_count()),    "W3 清空不得减少强计数");
        Check(1 == witness.WeakRefs(),                 "W3 清空必须释放旧目标的弱计数");
        Check(nullptr == v.get(),                      "W3 清空后弱引用自身应为空");
    }

    // ── W4：自赋值与同目标重复赋值 ──────────────────────────────────────
    // `inc_ref_weak` 的 `if(sd==sc.sd)return;` 短路必须真的短路：既不增也不减。
    void TestSelfAndSameTargetAssign()
    {
        Tracked::alive = 0;

        SharedPtr<Tracked> a(new Tracked(1));
        WeakView<Tracked> v(a);

        v = v;
        Check(1 == v.WeakRefs(),                     "W4 自赋值不得改变弱计数");
        Check(1 == static_cast<int>(v.use_count()),   "W4 自赋值不得改变强计数");

        WeakView<Tracked> w(a);          // A: weak=2
        v = w;                         // 同目标、不同持有者 ⇒ 仍须短路
        Check(2 == v.WeakRefs(),                     "W4 同目标重复赋值不得重复计数");
        Check(1 == Tracked::alive,                   "W4 同目标赋值不得销毁对象");
        Check(a.get() == v.get(),                    "W4 同目标赋值后仍指向原对象");
    }

    // ── W5：拷贝弱引用及其析构 ─────────────────────────────────────────
    void TestCopyAndDestroy()
    {
        Tracked::alive = 0;

        SharedPtr<Tracked> a(new Tracked(1));
        WeakView<Tracked> v(a);           // weak=1

        {
            WeakView<Tracked> c(v);      // 拷贝 ⇒ weak=2
            Check(2 == c.WeakRefs(),                     "W5 拷贝弱引用应 +1 弱计数");
            Check(1 == static_cast<int>(c.use_count()),   "W5 拷贝弱引用不得加强计数");
        }

        Check(1 == v.WeakRefs(),                     "W5 拷贝析构应恰好回落一次弱计数");
        Check(1 == Tracked::alive,                   "W5 弱引用生命周期内对象必须存活");
        Check(1 == static_cast<int>(a.use_count()),   "W5 弱引用析构不得减少强计数");
    }

    // ── W6：场上还有别的强引用（最隐蔽的形态）──────────────────────────
    // 强计数 2 时改绑，对象不会被销毁，只被偷走一次计数：现场无任何异常表现，
    // 直到 owner 真的释放完还差一次，对象永久泄漏；或反过来提前归零被销毁。
    void TestRebindWithExtraStrongRef()
    {
        Tracked::alive = 0;

        SharedPtr<Tracked> a(new Tracked(1));
        SharedPtr<Tracked> a2(a);         // A: strong=2
        SharedPtr<Tracked> b(new Tracked(2));
        const Tracked *raw_a = a.get();

        WeakView<Tracked> v(a);

        v = WeakPtr<Tracked>(b);          // ← 改绑

        Check(2 == Tracked::alive,                     "W6 还有第二个强引用时改绑不得销毁对象");
        Check(2 == static_cast<int>(a.use_count()),     "W6 改绑不得偷走强引用计数");
        Check(2 == static_cast<int>(a2.use_count()),    "W6 两处强引用必须给出同一计数");
        Check(raw_a == a.get() && raw_a == a2.get(),   "W6 改绑后两个 owner 都须仍可解析");

        a2 = SharedPtr<Tracked>();       // strong: 2 -> 1
        Check(2 == Tracked::alive,                     "W6 释放一个强引用后对象仍应存活");
        Check(1 == static_cast<int>(a.use_count()),     "W6 正常强释放应恰好减 1");
    }

    // ── W7：目标已失效之后再改绑 ───────────────────────────────────────
    // 弱引用者必须在「目标已死」时正确放下旧块（弱计数归零、块被释放），
    // 并且把自身干净地绑到新目标上；旧块不得因为漏放弱计数而永久驻留。
    void TestRebindAfterExpiry()
    {
        Tracked::alive = 0;

        SharedPtr<Tracked> b(new Tracked(9));
        const Tracked *raw_b = b.get();
        void *dead_block = nullptr;

        SharedPtr<Tracked> a(new Tracked(1));
        WeakView<Tracked> v(a);
        dead_block = v.Block();

        a = SharedPtr<Tracked>();        // 目标到期：对象析构，控制块因弱引用留下

        Check(1 == Tracked::alive,       "W7 强引用归零后对象应恰好析构一次");
        Check(!v.valid(),                "W7 目标已死时弱引用必须报告失效");
        Check(nullptr == v.lock().get(), "W7 已失效的弱引用不得升级成功");

        v = WeakPtr<Tracked>(b);         // ← 在失效块上改绑

        Check(dead_block != v.Block(),                     "W7 改绑后必须离开旧控制块");
        Check(1 == v.WeakRefs(),                           "W7 新目标应恰好 +1 弱计数");
        Check(raw_b == v.get() && raw_b == v.lock().get(),  "W7 改绑后新目标必须可解析、可升级");
        Check(1 == Tracked::alive,                         "W7 改绑失效块不得影响新目标生存");
    }

    // ── W8：WeakArray 同样语义（同一行修复覆盖数组控制块）───────────────
    void TestWeakArrayRebind()
    {
        Tracked::alive = 0;

        SharedArray<Tracked> a(new Tracked[2]);   // A: strong=1, 2 个元素
        SharedArray<Tracked> b(new Tracked[3]);   // B: strong=1, 3 个元素
        Tracked *raw_a = a.get();

        Check(5 == Tracked::alive, "W8 前置：两套数组元素都应构造");

        WeakArray<Tracked> v(a);
        v = WeakArray<Tracked>(b);              // ← 改绑

        Check(5 == Tracked::alive,                     "W8 数组改绑不得销毁仍被强持有的数组");
        Check(raw_a == a.get(),                        "W8 数组改绑后原 owner 仍可解析");
        Check(1 == static_cast<int>(a.use_count()),     "W8 数组改绑不得减少强计数");
        Check(b.get() == v.get(),                      "W8 数组弱引用应指向新目标");
    }

    // ── W9：反复来回改绑 ───────────────────────────────────────────────
    // 多次改绑必须等价于一次：计数不得逐步漂移（每轮偷走强计数会在某一轮
    // 把仍在世的对象打提前析构）。
    void TestRepeatedRebind()
    {
        Tracked::alive = 0;

        SharedPtr<Tracked> a(new Tracked(1));
        SharedPtr<Tracked> b(new Tracked(2));
        const Tracked *raw_a = a.get();
        const Tracked *raw_b = b.get();

        WeakView<Tracked> v(a);
        WeakView<Tracked> wa(a);           // 见证者：A 的弱计数下限恒为 1
        WeakView<Tracked> wb(b);           // 见证者：B 的弱计数下限恒为 1

        for (int round = 0; round < 6; ++round)
        {
            v = (0 == (round & 1)) ? WeakPtr<Tracked>(b) : WeakPtr<Tracked>(a);
        }

        Check(2 == Tracked::alive,                     "W9 六轮改绑后两个对象都必须仍存活");
        Check(raw_a == a.get() && raw_b == b.get(),    "W9 反复改绑不得让任何 owner 失去目标");
        Check(1 == static_cast<int>(a.use_count()),     "W9 A 的强计数必须仍为 1");
        Check(1 == static_cast<int>(b.use_count()),     "W9 B 的强计数必须仍为 1");
        Check(2 == wa.WeakRefs(),                      "W9 A 的弱计数必须只剩见证者 + v 落点");
        Check(1 == wb.WeakRefs(),                      "W9 B 的弱计数必须只剩见证者");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSmartWeakRebind"));

    TestFirstBind();
    TestRebindToAnotherTarget();
    TestClearToNull();
    TestSelfAndSameTargetAssign();
    TestCopyAndDestroy();
    TestRebindWithExtraStrongRef();
    TestRebindAfterExpiry();
    TestWeakArrayRebind();
    TestRepeatedRebind();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestSmartWeakRebind: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestSmartWeakRebind: %d 项全部通过 ===", g_passed);
    return 0;
}
