#pragma once

#include<hgl/vk/buffer/BufferOwner.h>

namespace hgl::graph{

class VulkanDevice;

/**
 * BufferView (Layer 3) —— 视图基类：算地址 / 定范围 / 给类型化读写语法
 *
 * 视图【不拥有】数据源：buffer / gpu_buf 都是引用，生命周期归调用方、registry 或数据池。
 *
 * 唯一的 CPU 可写区域（“窗口”）记录在基类，由两处提供：
 *   1. L2 的 Map()（MapWindow()）——窗口 = (offset_bytes, size_bytes)，
 *      可以只是 buffer 的一段（如 VAB 的 element_offset 窗口）；
 *   2. 外部内存（AttachWindow()）——Arena/池行段直接给出 CPU 基址，不经 Map/Unmap。
 * 各视图不再各自保存 mapped_pointer，只在窗口上做自己的类型化语法。
 *
 * 脏标记只走 L2：MarkWindowDirty() → IGPUBuffer::MarkDirty(窗口范围)。
 * 视图【不再自持 dirty】（消除与 L2 的双记账）；提交/上传由
 * ECS RenderBufferUploadSystem 按 L2 的脏范围统一执行。
 */
class BufferView
{
protected:
    BufferOwner *buffer  = nullptr;  // descriptor / GetBuffer() / static_cast — 非拥有
    IGPUBuffer   *gpu_buf = nullptr;   // 写路径专用，SetBuffer() 时同步赋值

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

protected:

    void SetBuffer(BufferOwner *buf);

    /** 映射窗口（幂等：同一窗口已映射则直接成功）。offset/size 单位：字节。 */
    bool MapWindow(VkDeviceSize offset_bytes, VkDeviceSize size_bytes);

    /** 挂接外部内存窗口（Arena/池行段）：不 Map、不标脏（宿主直写即生效）。 */
    void AttachWindow(void *ptr, VkDeviceSize size_bytes);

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
     * Returns the cached IGPUBuffer* for CPU writes.
     * Populated by SetBuffer(); nullptr for pure device-local buffers (no upload path).
     */
    IGPUBuffer       *GetGPUBuffer()       { return gpu_buf; }
    const IGPUBuffer *GetGPUBuffer() const { return gpu_buf; }

    // ===== 窗口访问：各视图用它实现自己的数据语法 =====
    void *        GetWindowData()   const { return window_ptr; }
    VkDeviceSize  GetWindowOffset() const { return window_offset; }
    VkDeviceSize  GetWindowSize()   const { return window_size; }
    bool          HasWindow()       const { return window_ptr != nullptr; }

    bool Write(const void *ptr, uint32_t offset, uint32_t size)
    {
        if(!gpu_buf) return false;
        return gpu_buf->Write(ptr, (VkDeviceSize)offset, (VkDeviceSize)size);
    }

    void Flush(uint32_t size)
    {
        if(gpu_buf)
            gpu_buf->MarkDirty(0, static_cast<VkDeviceSize>(size));
    }

};//class BufferView

}//namespace hgl::graph
