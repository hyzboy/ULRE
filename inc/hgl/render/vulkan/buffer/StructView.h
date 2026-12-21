#pragma once

#include<hgl/render/vulkan/buffer/BufferView.h>

#include<type_traits>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/**
 * 结构化缓冲区访问器
 *
 * CN: 将任意 C++ 结构体或类直接映射到 GPU 缓冲区，提供：
 * 1. 便捷的 CPU 端数据修改（像访问普通 C++ 对象一样）
 * 2. 自动 dirty 追踪
 * 3. 统一的 Commit 接口（兼容所有缓冲区类型：GPUOnly、ReBAR、StagedBuffer、RingBuffer）
 * 4. 自动 Map/Unmap 生命周期管理
 *
 * EN: Maps any C++ struct or class directly to GPU buffer, provides:
 * 1. Convenient CPU-side data modification (like accessing normal C++ objects)
 * 2. Automatic dirty tracking
 * 3. Unified Commit interface (compatible with all buffer types)
 * 4. Automatic Map/Unmap lifecycle management
 *
 * 使用示例 / Usage Example:
 * ```cpp
 * struct CameraData { glm::mat4 vp; glm::vec3 pos; };
 * auto camera_buf = device->CreateUBO(sizeof(CameraData));
 *
 * StructView<CameraData> cam_accessor(camera_buf);
 *
 * // 直接修改 CPU 端数据 / Modify CPU-side data directly
 * cam_accessor.Data()->vp = glm::mat4(1.0f);
 * cam_accessor.Data()->pos = glm::vec3(0, 0, 10);
 *
 * // 自动标记 dirty 并提交到 GPU
 * cam_accessor.Commit();  // 内部自动调用 Flush 如有需要
 * ```
 */
template<typename T>
class StructView:public BufferView
{
private:
    friend class Device;

public:
    VkDeviceSize aligned_size = 0;      ///< 映射窗口字节数（= buffer 大小）
    bool initialized = false;
    // 映射基址与脏标记统一由 BufferView 的窗口机制持有：
    // 不再自持 mapped_data / dirty（消除与 L2 的双记账）

private:
    // 引用型入口（`operator*`）在判死时给不出 nullptr，退而给这块视图自有的零值 scratch：
    // 写进去只会写进视图自己的内存，既不解引用已释放的映射，也不返回悬垂引用。
    // （宁可让数据静默丢失并留下判死日志，也不要 UAF。）
    mutable alignas(T) unsigned char scratch_[sizeof(T)] = {};

public:

    /**
     * CN: 内部 Map 操作（窗口 = 整块 buffer）
     * EN: Internal map operation
     */
    void MapInternal()
    {
        MapWindow(0, aligned_size);
    }

    void InitDefaultsIfNeeded()
    {
        if(initialized || !HasWindow())
            return;

        if constexpr (std::is_array_v<T>)
        {
            using Element = std::remove_extent_t<T>;
            constexpr size_t kCount = std::extent_v<T>;

            for(size_t i = 0; i < kCount; ++i)
                (*Data())[i] = Element();

            ImmediateUpdate();
        }
        else if constexpr (std::is_default_constructible_v<T>)
        {
            *Data() = T();
            ImmediateUpdate();
        }

        initialized = true;
    }

    StructView(BufferOwner *buf, VkDeviceSize aligned_size_param, bool take_ownership)
        : BufferView()
        , aligned_size(aligned_size_param)
    {
        SetBuffer(buf);
        MapInternal();
        InitDefaultsIfNeeded();
    }

    StructView(BufferOwner *buf, bool take_ownership = false)
        : BufferView()
        , aligned_size(buf ? buf->GetSize() : 0)
    {
        SetBuffer(buf);
        MapInternal();
        InitDefaultsIfNeeded();
    }

public:
    static StructView *Create(BufferOwner *buf, bool take_ownership = false)
    {
        return buf ? new StructView(buf, take_ownership) : nullptr;
    }

    /**
     * CN: 析构函数 - 自动 Unmap 和可选的 buffer 删除
     * EN: Destructor - auto unmap and optional buffer cleanup
     */
    ~StructView()
    {
        // 窗口由 BufferView 析构时统一解锁（UnmapInternal 已删除）
    }

    // 禁止拷贝 / Disable copy
    StructView(const StructView&) = delete;
    StructView& operator=(const StructView&) = delete;

    // 允许移动 / Allow move
    StructView(StructView&& other) noexcept
        : BufferView()
        , aligned_size(other.aligned_size)
    {
        MoveFrom(std::move(other));     // 窗口状态随 MoveFrom 一起搬
        other.aligned_size = 0;
    }

    StructView& operator=(StructView&& other) noexcept
    {
        if(this != &other)
        {
            UnmapWindow();
            SetBuffer(nullptr);

            MoveFrom(std::move(other));
            aligned_size = other.aligned_size;
            other.aligned_size = 0;
        }
        return *this;
    }

public:

public:

    /**
     * CN: 检查是否有效（数据源活着、有上传路径、有可用窗口）
     * EN: Check if valid (source alive, upload path present, window usable)
     */
    bool IsValid() const { return AccessAllowed() && gpu_buf != nullptr; }
    operator bool() const { return IsValid(); }

    /**
     * CN: 获取结构体数据指针
     * 修改此指针指向的数据后，需调用 MarkDirty() 或 Commit()
     * 数据源判死 ⇒ nullptr（写路径因此自然停止）
     * EN: Get struct data pointer (nullptr when the source is judged dead)
     * After modifying data through this pointer, call MarkDirty() or Commit()
     */
    T* Data() { return static_cast<T*>(GetWindowData()); }
    const T* Data() const { return static_cast<const T*>(GetWindowData()); }

    /**
     * CN: 箭头操作符 - 直接访问结构体成员
     * EN: Arrow operator - direct struct member access
     *
     * 判死时给不出 nullptr，因此返回 scratch 的地址：改它等于改一块永远不上 GPU 的零值。
     */
    T* operator->()
    {
        void *base = GetWindowData();
        return base ? static_cast<T*>(base) : reinterpret_cast<T*>(scratch_);
    }

    const T* operator->() const
    {
        const void *base = GetWindowData();
        return base ? static_cast<const T*>(base) : reinterpret_cast<const T*>(scratch_);
    }

    /**
     * CN: 解引用操作符（判死 ⇒ 零值 scratch 的引用）
     * EN: Dereference operator (zeroed scratch when dead)
     */
    T& operator*()
    {
        void *base = GetWindowData();
        return base ? *static_cast<T*>(base) : *reinterpret_cast<T*>(scratch_);
    }

    const T& operator*() const
    {
        const void *base = GetWindowData();
        return base ? *static_cast<const T*>(base) : *reinterpret_cast<const T*>(scratch_);
    }

    /**
     * CN: 标记为 dirty
     * EN: Mark as dirty
     */
    void MarkDirty()
    {
        // 脏范围 = 本视图窗口（整块 buffer）交 L2；视图不自持 dirty
        MarkWindowDirty();
    }

    /**
     * CN: 检查是否 dirty（判死 ⇒ false，不去碰可能已释放的 L2 对象）
     * EN: Check if dirty
     */
    bool IsDirty() const { return AccessAllowed() && gpu_buf ? gpu_buf->IsDirty() : false; }

public:

    /**
     * CN: 便利方法：修改数据并标记 dirty
     * EN: Convenience method: assign data and mark dirty
     */
    void Update(const T& data)
    {
        if(!HasWindow())
            return;

        *Data() = data;
        MarkWindowDirty();      // 拷贝数据 + 置脏
    }

public:

    /**
     * CN: 提交：把窗口范围标脏交 L2（数据本就在映射窗口里，无自我拷贝）
     * EN: Commit: mark the window range dirty on L2
     */
    void Commit()
    {
        // 先过生死门再读 gpu_buf（判死 ⇒ 直接返回，不碰可能已释放的 L2 对象）
        if(!HasWindow() || !gpu_buf)
            return;

        MarkWindowDirty();
    }

private:

    /**
     * CN: 立即 Update 的便利方法（和旧 UBOInstance::Update() 兼容）
     * 对应旧的 DeviceBufferMap::Update() 行为
     * EN: Convenience method for immediate update (compatible with old UBOInstance::Update())
     * Maps to old DeviceBufferMap::Update() behavior
     */
private:

    void ImmediateUpdate() const
    {
        if(!HasWindow() || !gpu_buf)
            return;

        gpu_buf->MarkDirty(0, static_cast<VkDeviceSize>(sizeof(T)));
    }

    /**
     * CN: 代理 Buffer::Write 方法 - 用于部分数据更新
     * EN: Proxy Buffer::Write method - for partial data update
     * 用于更新结构体中的某个字段而不是整个结构体
     */
public:

    bool Write(const void *ptr, uint32_t offset, uint32_t size)
    {
        // BufferView::Write guards on gpu_buf internally.
        return BufferView::Write(ptr, offset, size);
    }

    /**
     * CN: 获取结构体大小（编译时常量）
     * EN: Get struct size (compile-time constant)
     */
    static constexpr VkDeviceSize GetSize()
    {
        return sizeof(T);
    }
};

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
