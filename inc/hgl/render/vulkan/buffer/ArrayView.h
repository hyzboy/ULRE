#pragma once

#include<hgl/render/vulkan/buffer/BufferView.h>
#include<cassert>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/**
 * 结构化缓冲区数组访问器
 *
 * CN: 将任意 C++ 结构体数组直接映射到 GPU SSBO 缓冲区，提供：
 * 1. 类型安全的 operator[] 元素访问（像访问普通 C++ 数组一样）
 * 2. 脏范围只交 L2（GPUBuffer::MarkDirty），视图不自持 dirty
 * 3. 统一的 Commit 接口 = 把窗口范围标脏（兼容所有缓冲实现）
 * 4. 窗口（Map/Unmap 或外部内存）由 BufferView 统一管理
 * 5. 元素窗口 (element_offset, element_count) + Bind 重绑：视图可指向 buffer 的任意段
 * 6. 不拥有数据源：buffer/gpu_buf 只是引用（views never own their source）
 *
 * EN: Maps any C++ struct array directly to a GPU SSBO buffer, providing:
 * 1. Type-safe operator[] element access (like a normal C++ array)
 * 2. Automatic dirty tracking
 * 3. Unified Commit interface (compatible with all buffer types)
 * 4. Automatic Map/Unmap lifecycle management
 *
 * 使用示例 / Usage Example:
 * ```cpp
 * auto* view = ArrayView<Color4f>::Create(buffer, count);
 *
 * for (uint32_t i = 0; i < view->GetCount(); i++)
 *     (*view)[i] = GetColor4f(colors[i], 1.0f);
 *
 * view->Commit();     // 提交到 GPU
 * ```
 */
template<typename T>
class ArrayView : public BufferView
{
private:
    uint32_t      element_count = 0;                           ///< 数组元素数量 / Element count
    uint32_t      stride_bytes  = 0;                           ///< 行距字节数（0=sizeof(T) 紧密排布；Arena 路径=sizeof(T) 且 16B 对齐）

    // 引用型入口在判死时给不出 nullptr，退而给这块视图自有的零值 scratch：
    // 调用方写进去只会写进视图自己的内存，既不解引用已释放的映射，也不返回悬垂引用。
    // （宁可让数据静默丢失并留下判死日志，也不要 UAF。）
    mutable alignas(T) unsigned char scratch_[sizeof(T)] = {};

    // 映射基址/范围/脏标记统一由 BufferView 的窗口机制持有：
    // 不再自持 mapped_data / dirty / host_direct（原先的 host_direct 即"外部窗口"）
    // 数据源的生命周期也不在本类：buffer/gpu_buf 只是引用
    // （外部窗口模式连 buffer 都没有）——views never own their source.

    friend class Device;

private:

    // 元素窗口 = (element_offset, element_count)：窗口可以只是 buffer 的一段
    // （VertexAttribBuffer/索引缓冲子分配、池行段窗口都靠它），窗口偏移记在基类 window_offset 里。
    explicit ArrayView(BufferOwner *buf, uint32_t element_offset, uint32_t count)
        : BufferView()
        , element_count(count)
    {
        SetBuffer(buf);

        if (element_count > 0)
            MapWindow(static_cast<VkDeviceSize>(element_offset) * sizeof(T),
                      static_cast<VkDeviceSize>(element_count) * sizeof(T));
    }

    explicit ArrayView(BufferOwner *buf, uint32_t count)
        : ArrayView(buf, 0, count)
    {
    }

    // Arena+BDA 路径：直写宿主窗口（外部窗口 = 行段基址，不经 Map/Unmap）。
    // 必须显式给出宿主：外部窗口同样要能被判死，否则「窗口指针 + 空 buffer」就是一枚
    // 无人认领的裸指针，宿主行池回收后视图仍会照着写。
    explicit ArrayView(BufferOwner *host_owner, void *host_base, uint32_t count, uint32_t in_stride)
        : BufferView()
        , element_count(count)
        , stride_bytes(in_stride)
    {
        AttachWindow(host_base, static_cast<VkDeviceSize>(sizeof(T)) * element_count, host_owner);
    }

    bool CommitInternal()
    {
        if (!buffer)
            return false;       // 连宿主都没有：无从标脏，也无从提交

        if (window_external)
            return true;        // 外部窗口（Arena 直写）：宿主内存即 GPU 可见，无需提交

        if (!GetGPUBuffer())
            return false;       // 判死（已带判死日志）或纯 device-local 无上传路径

        // 数据本就在映射窗口里，只需把脏范围交给 L2。
        // 原先那句 gpu_buf->Write(mapped_data, 0, size) 是"映射区拷回映射区"的自我 memcpy
        // （StagedBuffer::Write = memcpy 到 staging + MarkDirty），去掉后语义不变。
        MarkWindowDirty();
        return true;
    }

public:

    ArrayView() = default;

    /**
     * CN: 工厂方法 —— 从已有 BufferOwner 创建数组访问器
     * EN: Factory — create from an existing BufferOwner
     *
     * @param buf   已创建的 GPU 缓冲区（大小须 >= sizeof(T) * count）
     * @param count 数组元素数量
     */
    static ArrayView* Create(BufferOwner *buf, uint32_t count)
    {
        if (!buf || count == 0)
            return nullptr;

        return new ArrayView(buf, count);
    }

    ~ArrayView()
    {
        UnmapWindow();          // 只解自己的窗口：数据源不归视图，不在此释放

        buffer  = nullptr;
        gpu_buf = nullptr;
    }

    /**
     * CN: 重绑数据源与元素窗口（视图可反复指向不同 buffer/段，不拥有数据源）
     * EN: Rebind source and element window (the view owns nothing).
     */
    void Bind(BufferOwner *buf, uint32_t element_offset = 0, uint32_t count = 0)
    {
        element_count = count;
        SetBuffer(buf);         // 换源会解除旧窗口（外部窗口除外）

        if (element_count > 0)
            MapWindow(static_cast<VkDeviceSize>(element_offset) * sizeof(T),
                      static_cast<VkDeviceSize>(element_count) * sizeof(T));
    }

    // 禁止拷贝 / Disable copy
    ArrayView(const ArrayView&) = delete;
    ArrayView& operator=(const ArrayView&) = delete;

    // 允许移动 / Allow move
    ArrayView(ArrayView&& other) noexcept
        : BufferView()
        , element_count(other.element_count)
        , stride_bytes(other.stride_bytes)
    {
        MoveFrom(std::move(other));     // 窗口（基址/范围/外部标志）随 MoveFrom 一起搬
        other.element_count = 0;
        other.stride_bytes  = 0;
    }

    ArrayView& operator=(ArrayView&& other) noexcept
    {
        if (this != &other)
        {
            UnmapWindow();
            SetBuffer(nullptr);

            MoveFrom(std::move(other));
            element_count = other.element_count;
            stride_bytes  = other.stride_bytes;

            other.element_count = 0;
            other.stride_bytes  = 0;
        }
        return *this;
    }

public:

    /**
     * CN: 检查是否有效（已映射且元素数 > 0）
     * EN: Check if valid (mapped and non-empty)
     */
    bool IsValid() const { return HasWindow() && element_count > 0; }
    operator bool() const { return IsValid(); }

    /**
     * CN: 返回元素数量
     * EN: Return element count
     */
    uint32_t GetCount() const { return element_count; }

    /**
     * CN: 元素窗口在 buffer 内的起始元素号（窗口偏移 / sizeof(T)；
     *     外部窗口（Arena/池行段）恒为 0）
     * EN: First element index of the window inside the buffer.
     */
    uint32_t GetElementOffset() const
    {
        return sizeof(T) ? uint32_t(GetWindowOffset() / sizeof(T)) : 0;
    }

    /**
     * CN: 获取底层缓冲区
     * EN: Get underlying buffer
     *
     * 注意：这是**不过生死门**的裸身份出口（读 descriptor、比句柄、按 owner 取设备地址都用它）。
     * 需要「拿到就能安全用」的语义请用 `BeginAccess()` 租约；只有租约能真正阻止载荷被回收。
     */
    BufferOwner* GetBuffer() { return buffer; }
    const BufferOwner* GetBuffer() const { return buffer; }

    /**
     * CN: 获取数组基址指针（用于批量操作）
     * EN: Get array base pointer (for bulk operations)
     */
    T* GetData() { return static_cast<T*>(GetWindowData()); }
    const T* GetData() const { return static_cast<const T*>(GetWindowData()); }

    /**
     * CN: 下标访问 —— 返回对第 idx 个元素的引用
     *     修改后须调用 MarkDirty() + Commit()，或直接调用 Commit()
     *     数据源判死（或窗口未挂上）⇒ 返回视图自有的零值 scratch，绝不返回悬垂引用
     * EN: Subscript access — returns reference to element at idx
     *     After modification, call MarkDirty() + Commit(), or just Commit()
     *     Dead source (or no window) ⇒ a zeroed view-owned scratch, never a dangling reference
     */
    T& operator[](uint32_t idx)
    {
        assert(idx < element_count && "ArrayView: index out of range (project bug)");

        // 一次过门：GetWindowData() 已含生死判定与判死日志，不要再重复判一次。
        void *base = GetWindowData();
        if (!base || element_count == 0)
            return *reinterpret_cast<T *>(scratch_);   // count==0 时下标兜底会下溢，只能给 scratch

        if (idx >= element_count)
            idx = element_count - 1;    // Release 兜底：宁读末行也不越界写

        if (stride_bytes)
            return *(T *)(reinterpret_cast<uint8_t *>(base) + size_t(idx) * stride_bytes);

        return static_cast<T *>(base)[idx];
    }

    const T& operator[](uint32_t idx) const
    {
        assert(idx < element_count && "ArrayView: index out of range (project bug)");

        const void *base = GetWindowData();
        if (!base || element_count == 0)
            return *reinterpret_cast<const T *>(scratch_);

        if (idx >= element_count)
            idx = element_count - 1;

        if (stride_bytes)
            return *(const T *)(reinterpret_cast<const uint8_t *>(base) + size_t(idx) * stride_bytes);

        return static_cast<const T *>(base)[idx];
    }

    /**
     * CN: 标记整个缓冲区为 dirty（下次 Commit 时全量上传）
     * EN: Mark entire buffer dirty (full upload on next Commit)
     */
    void MarkDirty()
    {
        // 脏范围交 L2（窗口 = 整个数组；staging/显存由 L2 决定），视图不自持 dirty
        MarkWindowDirty();
    }

    /**
     * CN: 检查是否有未提交的修改（数据源判死 ⇒ false，不去碰可能已释放的 L2 对象）
     * EN: Check if there are uncommitted modifications
     */
    bool IsDirty() const
    {
        const GPUBuffer *upload = GetGPUBuffer();
        return upload ? upload->IsDirty() : false;
    }

    /**
     * CN: 提交修改到 GPU（仅当 dirty 时）
     * EN: Commit modifications to GPU (marks the window range dirty on L2)
     */
    void Commit() { CommitInternal(); }

    /**
     * CN: 获取单个元素字节大小（编译期常量）
     * EN: Get single element byte size (compile-time constant)
     */
    static constexpr VkDeviceSize GetElementSize() { return sizeof(T); }

    /**
     * CN: 获取总缓冲区字节大小
     * EN: Get total buffer byte size
     */
    VkDeviceSize GetTotalSize() const
    {
        const VkDeviceSize stride = stride_bytes ? stride_bytes : sizeof(T);
        return stride * element_count;
    }

};//class ArrayView

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
