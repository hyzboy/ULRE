#pragma once

#include<hgl/render/vulkan/buffer/BufferOwner.h>
#include<hgl/render/vulkan/buffer/BufferAccess.h>
#include<hgl/core/ResourceBorrow.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

class Device;

/**
 * BufferViewAccess —— 一次显式访问的凭证（move-only，RAII 归还）。
 *
 * 它不是「更方便的写法」，而是本步**唯一**能跨回收点存活的访问形态：凭证内部是一次
 * 真实的注册表租约（`ResourceBorrow`），租约未归还期间
 * `ResourceControlStore::Release` 只能把载荷挂成 `release_pending` 延迟交出，
 * 退役环也因此停在 `WaitingBorrowCount` —— 于是「拿到指针后对象被回收」这条
 * 时间窗在结构上不可能发生。凭证析构/`Return()` 即归还租约。
 *
 * 与视图级判据（`IsOwnerAlive()` / `IsBindingValid()`）的分工：
 *   * 视图级复核是**每个公共入口一次**的门，解决「已死对象被继续使用」，
 *     但它不能阻止门打开之后对象才死 —— 那需要租约；
 *   * 租约只解决「不被回收」，不解决「已被逻辑释放」，因此两者都要过。
 *
 * 未登记的数据源（临时/暂存缓冲，无句柄）拿不到租约：此时 `IsRegistered()` 为
 * false，凭证只提供「窗口可用性」，生命周期仍由宿主保证（与改造前一致，不假装更强）。
 */
class BufferViewAccess
{
    friend class BufferView;

private:
    using Lease = hgl::ResourceBorrow<hgl::BufferTag, BufferOwner>;

    Lease  lease_{};                  ///< 真实租约；未登记/借用失败 ⇒ 无效
    bool   usable_     = false;       ///< 门已开：此刻窗口可用（见 `IsValid()`）
    bool   registered_ = false;       ///< 数据源已登记 ⇒ 拿到了表可借

public:
    BufferViewAccess() = default;

    BufferViewAccess(BufferViewAccess &&other) noexcept
        : lease_(static_cast<Lease &&>(other.lease_)), usable_(other.usable_), registered_(other.registered_)
    {
        other.usable_     = false;
        other.registered_ = false;
    }

    BufferViewAccess &operator=(BufferViewAccess &&other) noexcept
    {
        if(this != &other)
        {
            Return();
            lease_      = static_cast<Lease &&>(other.lease_);
            usable_     = other.usable_;
            registered_ = other.registered_;
            other.usable_     = false;
            other.registered_ = false;
        }
        return *this;
    }

    BufferViewAccess(const BufferViewAccess &) = delete;
    BufferViewAccess &operator=(const BufferViewAccess &) = delete;
    ~BufferViewAccess() { Return(); }

    /// 凭证是否可用（数据源活着、身份对得上、窗口存在）。
    bool IsValid() const { return usable_ && (!registered_ || lease_.IsValid()); }
    explicit operator bool() const { return IsValid(); }

    /// 是否真的借到租约（未登记源只有窗口可用性，没有租约）。
    bool HasLease() const { return lease_.IsValid(); }

    /// 数据源是否已登记（有句柄身份）。
    bool IsRegistered() const { return registered_; }

    /// 借用结论；未登记 ⇒ `StoreUnavailable`。供调用方区分「死了」与「退役中」。
    hgl::BorrowStatus GetStatus() const { return lease_.GetStatus(); }

    /// 借到的载荷；未借到 ⇒ nullptr（凭证可用不等于有租约，见 `HasLease()`）。
    BufferOwner *GetPayload() const { return IsValid() ? lease_.Get() : nullptr; }
    BufferOwner *operator->() const { return GetPayload(); }

    /// 归还租约（幂等）。归还之后注册表才可能完成被推迟的物理回收。
    void Return()
    {
        // 只在真持有租约时归还：Reset() 会把结论改写成 Released，
        // 借取失败的原因（Closing / StaleIdentity…）要原样留给调用方看。
        if(lease_.IsValid())
            lease_.Reset();

        usable_     = false;
        registered_ = false;
    }
};//class BufferViewAccess

/**
 * BufferView (Layer 3) —— 视图基类：算地址 / 定范围 / 给类型化读写语法
 *
 * 视图【不拥有】数据源：buffer / gpu_buf 都是引用，生命周期归调用方、registry 或数据池。
 *
 * 访问契约（rh4-buffer-access-contract）：数据源一旦销毁或同址重建，视图的每一个公共
 * 入口都必须自己判死，而不是指望调用方记得先查。因此本类把生死门收敛到一个函数
 * `AccessAllowed()`，所有会触达 `gpu_buf` / `window_ptr` 的入口一律先过它：
 *   * 返回指针的入口（`GetGPUBuffer` / `GetWindowData`）⇒ 判死时给 `nullptr`；
 *   * 返回引用的入口（子视图的 `operator*` / `operator[]`）⇒ 给对象内零值 scratch，
 *     绝不返回悬垂引用；
 *   * 动作类入口（`MapWindow` / `MarkWindowDirty` / `Write` / `Flush`）⇒ 判死时 no-op。
 * 析构路径 `~BufferView → UnmapWindow` 尤其不能碰 `gpu_buf`：载荷先死时那块
 * `GPUBuffer` 已随 `~BufferOwner` 释放，解引用即 UAF —— 映射随之作废，跳过即可。
 *
 * 门开不等于永久安全：视图级复核只保证「调用这一刻」的可用性（单线程语义精确）。
 * 需要跨越回收点（退役环、延迟销毁）继续持有可写指针时，用 `BeginAccess()` 取一次
 * 真实注册表租约，租约存续期间载荷不会被交出（见 `BufferViewAccess`）。
 *
 * 线程边界（本步的诚实说明）：HGL 没有「取当前线程 ID」的 API，视图层无法自行强制
 * 「只有登记线程能借用/归还」。控制存储本身也无同步（`ResourceControlStore` 约定由
 * 所有者线程独占），因此本契约要求：**发起/归还租约、以及改动视图绑定，必须在登记该
 * 缓冲的所有者线程上做**；跨线程只允许读取原子门的结果（判死是原子的，不会崩）。
 * 该约定由 `TestBufferHandleLifecycle` 的 BO-18 并发压测覆盖「工作线程乱用判不死」。
 *
 * 唯一的 CPU 可写区域（“窗口”）记录在基类，由两处提供：
 *   1. L2 的 Map()（MapWindow()）——窗口 = (offset_bytes, size_bytes)，
 *      可以只是 buffer 的一段（如 VertexAttribBuffer 的 element_offset 窗口）；
 *   2. 外部内存（AttachWindow()）——Arena/池行段直接给出 CPU 基址，不经 Map/Unmap。
 * 各视图不再各自保存 mapped_pointer，只在窗口上做自己的类型化语法。
 *
 * 脏标记只走 L2：MarkWindowDirty() → GPUBuffer::MarkDirty(窗口范围)。
 * 视图【不再自持 dirty】（消除与 L2 的双记账）；提交/上传由
 * ECS RenderBufferUploadSystem 按 L2 的脏范围统一执行。
 */
class BufferView
{
protected:
    BufferOwner *buffer  = nullptr;  // descriptor / GetBuffer() / static_cast — 非拥有
    GPUBuffer   *gpu_buf = nullptr;   // 写路径专用，SetBuffer() 时同步赋值

    // ---- 绑定身份：视图指向的到底是「哪一块分配的哪一段、第几代」----
    // 只存裸 buffer 指针的视图无法区分「同一个对象」与「同址重建的新对象」，
    // 而后者正是旧 BDA / 旧映射窗口静默命中的形态。四者一起记：
    //   handle —— 拥有这份分配的句柄（未登记的数据源为无效句柄）
    //   bound_owner_id / bound_version —— 绑定瞬间的载荷身份与槽位代际
    //   bound_liveness_ —— 载荷存活令牌的弱引用（复核时不解引用载荷）
    // 复核**以载荷存活令牌为准**（不解引用载荷），并校验令牌自带的登记身份与绑定瞬间
    // 记录的句柄/身份/代际三者完全一致；句柄本身不能当唯一判据 —— 未登记资源释放后
    // 槽号与代际都会被复用，而令牌不会。
    BufferHandle handle_;
    uint64_t     bound_owner_id = 0;
    uint32_t     bound_version  = 0;

    hgl::WeakPtr<BufferLiveness> bound_liveness_;

    // ---- 窗口：唯一记录的 CPU 可写区域 ----
    void *        window_ptr      = nullptr;    ///< 窗口基址（buffer 映射 或 外部内存）
    VkDeviceSize  window_offset   = 0;          ///< 窗口在 buffer 内的字节偏移
    VkDeviceSize  window_size     = 0;          ///< 窗口字节数
    bool          window_external = false;      ///< true = 指向外部内存：Map/Unmap/标脏均 no-op

    mutable bool  dead_reported_  = false;      ///< 判死日志每视图只报一次，避免热路径刷屏

protected:

    void SetBuffer(BufferOwner *buf);

    /**
     * 唯一的生死门：数据源仍然活着 ⇒ true。所有触达 `gpu_buf` / `window_ptr` 的
     * 公共入口必须先过它（判死同时留一条一次性日志，便于把误用暴露到测试里）。
     *
     * 判据取「令牌锁得住」而不是 `IsBindingValid()`：未登记的临时/暂存缓冲同样活着，
     * 同样允许读写自己的窗口；版本敏感的长期绑定才需要 `IsBindingValid()`。
     * `buffer == nullptr`（空视图 / 被移空的视图）同样判死。实现见 BufferView.cpp。
     */
    bool AccessAllowed() const;

    /** 判死一次性日志（热路径不刷屏）。 */
    void ReportDeadOnce() const;

    /** 映射窗口（幂等：同一窗口已映射则直接成功）。offset/size 单位：字节。 */
    bool MapWindow(VkDeviceSize offset_bytes, VkDeviceSize size_bytes);

    /**
     * 挂接外部内存窗口（Arena/池行段）：不 Map、不标脏（宿主直写即生效）。
     *
     * 外部窗口没有「数据源」，因此必须显式交出**宿主载荷**来铸造存活令牌：
     * 没有宿主 ⇒ 无法判生死 ⇒ 拒绝挂接（宁可拿不到指针，也不要一个永远判不死的窗口）。
     * 宿主与视图自身绑定不一致时也拒绝：那意味着窗口挂在别人的分配上，身份从此对不上。
     */
    void AttachWindow(void *ptr, VkDeviceSize size_bytes, BufferOwner *host_owner);

    /** 解除窗口（外部窗口只清记录）。 */
    void UnmapWindow();

    /** 把窗口范围标脏交 L2；无 gpu_buf 或外部窗口时 no-op。 */
    void MarkWindowDirty();

    void MoveFrom(BufferView &&other)
    {
        buffer        = other.buffer;
        gpu_buf       = other.gpu_buf;
        handle_       = other.handle_;
        bound_owner_id= other.bound_owner_id;
        bound_version = other.bound_version;
        bound_liveness_= other.bound_liveness_;

        window_ptr      = other.window_ptr;
        window_offset   = other.window_offset;
        window_size     = other.window_size;
        window_external = other.window_external;

        other.buffer    = nullptr;
        other.gpu_buf   = nullptr;
        other.handle_   = BufferHandle();
        other.bound_owner_id = 0;
        other.bound_version  = 0;
        other.bound_liveness_= hgl::WeakPtr<BufferLiveness>();
        other.window_ptr      = nullptr;
        other.window_offset   = 0;
        other.window_size     = 0;
        other.window_external = false;

        // 移过来的是一条新绑定的生死状态，日志额度也重新计一次。
        dead_reported_ = false;
    }

public:
    BufferView() = default;
    virtual ~BufferView();

    BufferView(const BufferView &) = delete;
    BufferView &operator=(const BufferView &) = delete;

    BufferOwner *GetBuffer()             { return buffer; }
    const BufferOwner *GetBuffer() const { return buffer; }

    // ===== 绑定身份：子视图必须能说清自己挂在哪一份分配的哪一代上 =====
    // 这些值在 SetBuffer() 瞬间快照，之后不随数据源变化自动更新；
    // 消费者（依赖登记、BDA 发布、脏范围上传）据此判定视图是否仍然有效。

    /** 拥有本视图数据源的句柄；未登记的数据源（临时/暂存缓冲）为无效句柄。 */
    BufferHandle GetBufferHandle() const { return handle_; }

    /** 绑定瞬间的载荷唯一身份（BufferOwner::GetUniqueID()）。 */
    uint64_t     GetBindOwnerID()  const { return bound_owner_id; }

    /** 绑定瞬间的槽位代际；0 = 数据源未登记，无版本身份。 */
    uint32_t     GetBindVersion()  const { return bound_version; }

    /**
     * 数据源本身是否仍然活着（只看存活令牌，**不解引用载荷**）。
     *
     * 与 `IsBindingValid()` 的区别：本函数对**未登记**的数据源同样成立
     * （临时/暂存缓冲没有句柄，但它们确实是活的）。因此它是「能不能安全使用
     * 这条视图持有的窗口/地址」的正确判据；而 `IsBindingValid()` 回答的是
     * 「它还是不是当初登记的那一份分配的那一代」，用于版本敏感的长期绑定。
     */
    bool IsOwnerAlive() const { return bool(bound_liveness_.lock()); }

    /**
     * 现场复核绑定身份是否仍然成立。
     *
     * **不解引用 `buffer`**：载荷可能已销毁（UAF），也可能在同一地址重建（ABA）。
     * 判据是「载荷存活令牌 + 令牌自带的登记身份」，据此区分以下几种状态：
     *   1. 未登记、载荷还活着 ⇒ `false`（临时/暂存缓冲；用 `IsOwnerAlive()` 判可用窗口）；
     *   2. 已登记、载荷还活着、身份与代际都对得上 ⇒ `true`；
     *   3. 同址重建（新载荷、新令牌）⇒ `false`（旧令牌锁不住，或身份对不上）；
     *   4. 载荷已死、槽位已释放 ⇒ `false`；
     *   5. 载荷已死但槽位仍在延迟退役窗口内（句柄仍 Resolve）⇒ 本函数返回 `false`，
     *      注册表侧要判到这一层需查槽表，或由退役环在失效时反向通知视图 —— 那属于
     *      `rh4-buffer-access-contract`（退役环对所有资源族通用，本步不改动）。
     *
     * `bound_version == 0` 等价于「数据源从未登记」：`BindHandle` 成功后令牌的
     * owner_id/generation 才会非 0，因此该判据确实把登记状态纳入了。
     */
    bool IsBindingValid() const
    {
        // 未登记的数据源没有可依赖的版本身份。
        if(bound_owner_id == 0 || bound_version == 0)
            return false;

        // 令牌锁不住 ⇒ 载荷已销毁，或同址重建换成了新令牌。
        auto alive = bound_liveness_.lock();
        if(!alive)
            return false;

        // 令牌自带登记身份 ⇒ 错绑/同址重建/未登记都会在这里露出来。
        // 记录的句柄也必须与令牌同一代，否则绑定本身自相矛盾。
        if(!handle_.IsValid() || handle_.Generation() != alive->generation)
            return false;

        return alive->owner_id == bound_owner_id &&
               alive->generation == bound_version;
    }

    /**
     * Returns the cached GPUBuffer* for CPU writes.
     * Populated by SetBuffer(); nullptr for pure device-local buffers (no upload path).
     *
     * 数据源已判死时同样给 nullptr：那块 `GPUBuffer` 可能已随载荷一起释放。
     */
    GPUBuffer       *GetGPUBuffer()       { return AccessAllowed() ? gpu_buf : nullptr; }
    const GPUBuffer *GetGPUBuffer() const { return AccessAllowed() ? gpu_buf : nullptr; }

    // ===== 窗口访问：各视图用它实现自己的数据语法 =====

    /** 窗口基址；数据源判死 ⇒ nullptr（写路径因此自然停止，不会落到已释放的映射上）。 */
    void *        GetWindowData()   const { return AccessAllowed() ? window_ptr : nullptr; }
    VkDeviceSize  GetWindowOffset() const { return window_offset; }
    VkDeviceSize  GetWindowSize()   const { return window_size; }

    /// 是否记录了一段窗口（**不做生死复核**，只给视图内部使用：
    /// 复核后还要用它的入口自己会再判一次，内部路径据此区分「没挂窗口」与「窗口已死」）。
    bool HasWindowRecord() const { return window_ptr != nullptr; }

    /// 是否有一块**当前可用**的窗口（判死 ⇒ false，与 `GetWindowData()` 同一口径）。
    bool HasWindow() const { return AccessAllowed() && window_ptr != nullptr; }

    /**
     * 将当前窗口铸成可长期持有的自校验值（`MappedWindow::Resolve()` 每次复核）。
     * 判死时给出空值；铸造过程**不解引用载荷**，身份直接取自绑定快照。
     */
    MappedWindow GetWindowToken() const;

    /**
     * 发起一次带真实租约的访问（唯一能跨越回收点存活的访问凭证）。
     *
     * 流程：生死门 → 取控制存储（经存活令牌，不解引用载荷）→ 注册表借用 → 交出租约。
     * 借用失败（身份过期 / 域关闭 / 退役中）时凭证判为不可用，视图级门也一并拒掉，
     * 于是「注册表已不认这个句柄」与「载荷还没死」两种状态被统一成「不能用」。
     *
     * 契约：只能在**登记该缓冲的所有者线程**上调用与归还（控制存储无同步，
     * 且 HGL 无线程 ID API，见类注释的线程边界）。凭证存续期间请勿递归再取凭证。
     */
    BufferViewAccess BeginAccess();

    bool Write(const void *ptr, uint32_t offset, uint32_t size)
    {
        if(!AccessAllowed() || !gpu_buf) return false;
        return gpu_buf->Write(ptr, (VkDeviceSize)offset, (VkDeviceSize)size);
    }

    void Flush(uint32_t size)
    {
        if(!AccessAllowed() || !gpu_buf) return;
        gpu_buf->MarkDirty(0, static_cast<VkDeviceSize>(size));
    }

};//class BufferView

/**
 * BufferViewProof —— 视图派生访问器的「门证」基类。
 *
 * 为什么要有它：`ArrayView` / `StructView` 的入口可以直接问基类，但
 * `TypedArrayView` 的数据语法住在成员 `RawDataAccess<T>` 里，元素级的
 * `operator[]` / `Get()` 拿不到视图本身。让访问器继承一枚指向所属视图的门证，
 * 这些入口就能用同一个判据拒绝（判据仍只有「数据源是否还活着」一处实现）。
 *
 * 语义：
 *   * 门证为空（访问器由视图之外的地方手工铸造）⇒ 放行，生命周期由宿主自证
 *     —— 与改造前一致，不假装更强；视图内部一律会盖上证。
 *   * 门证指向的视图判死 ⇒ 指针型给 nullptr，引用型给对象内的零值 scratch。
 *
 * 注意：视图被**移动**后，成员访问器里的门证仍指向被移空的源视图，必须由新宿主
 * 重新盖证（见 `TypedArrayView` 的移动路径），否则整条访问链会一直拒绝。
 */
template<typename DataAccessType> class TypedArrayView;

class BufferViewProof
{
    // 注意必须写成模板友元：只写 `friend class TypedArrayView;` 会在本作用域另起一个
    // 同名非模板类，与真正的 `TypedArrayView<DataAccessType>` 不是同一实体，友谊落空。
    template<typename> friend class TypedArrayView;

protected:
    const BufferView *view_ = nullptr;

    void SetViewProof(const BufferView *view) { view_ = view; }

    /// 数据源可用 ⇒ true（无证的宿主自证访问器同样放行）。
    bool AccessAllowed() const { return !view_ || view_->IsOwnerAlive(); }

    /// 证已挂上且原主已死 ⇒ true（移动路径据此判断需要重盖证）。
    bool HasStaleProof() const { return view_ && !view_->IsOwnerAlive(); }
};//class BufferViewProof

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
