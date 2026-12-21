#pragma once

#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/VertexAttribDataAccess.h>
#include<hgl/render/vulkan/buffer/BufferView.h>
#include<hgl/render/vulkan/Device.h>

#include<type_traits>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/**
 * 原始类型数据访问器（单元素类型）
 * CN: 用于单通道顶点缓冲和 IndexBuffer 的轻量级包装器
 * EN: Lightweight wrapper for single-channel 顶点缓冲 and IndexBuffer
 *
 * 提供与 VertexAttribDataAccess 兼容的接口，但直接返回原始指针
 *
 * 访问契约（rh4-buffer-access-contract）：本类只持有从视图窗口里取到的**裸区间**，
 * 区间本身无法自证生死，因此继承 `BufferViewProof` 借用所属视图的生死门：
 * 数据源判死 ⇒ 指针型入口（`Get` / 类型转换 / `Begin`）给 nullptr、写型入口（`Write` /
 * `WriteData` / `Seek`）拒绝、引用型入口（`operator[]`）给自有的零值 scratch。
 * 门证为空的访问器（视图之外手工铸造）仍然放行 —— 与改造前一致，不假装更强。
 */
template<typename T>
class RawDataAccess : public BufferViewProof
{
public:
    using value_type = T;  // 类型别名，用于模板元编程

private:
    T *data;
    T *data_end;
    T *access;
    size_t count;

    // 引用型入口判死时的退路（理由见 BufferView 的访问契约注释）
    mutable alignas(T) unsigned char scratch_[sizeof(T)] = {};

public:
    RawDataAccess(size_t _count, T *_data)
        : data(_data)
        , count(_count)
        , access(nullptr)
    {
        if(data && count > 0)
            data_end = data + count;
        else
            data_end = nullptr;
    }

    virtual ~RawDataAccess() = default;

    static RawDataAccess<T>* Create(size_t count, void *ptr)
    {
        return new RawDataAccess<T>(count, static_cast<T*>(ptr));
    }

    bool IsValid() const { return AccessAllowed() && data != nullptr; }

    T* Begin(size_t offset = 0)
    {
        if(!AccessAllowed() || !data)
            return nullptr;

        access = (offset < count) ? (data + offset) : data;
        return access;
    }

    void End()
    {
        access = nullptr;
    }

    bool Seek(size_t offset)
    {
        if(!AccessAllowed() || !data || offset >= count)
            return false;

        access = data + offset;
        return true;
    }

    bool Write(const T& value)
    {
        if(!AccessAllowed() || !access || access >= data_end)
            return false;

        *access++ = value;
        return true;
    }

    bool WriteData(const T *ptr, uint32_t number)
    {
        if(!AccessAllowed() || !access || access + number > data_end || !ptr)
            return false;

        memcpy(access, ptr, number * sizeof(T));
        access += number;
        return true;
    }

    // 直接访问指针（判死 ⇒ nullptr，调用方的写路径因此自然停止）
    T* Get() { return AccessAllowed() ? data : nullptr; }
    const T* Get() const { return AccessAllowed() ? data : nullptr; }
    operator T*() { return AccessAllowed() ? data : nullptr; }
    operator const T*() const { return AccessAllowed() ? data : nullptr; }

    T& operator[](size_t index)
    {
        if(!AccessAllowed() || !data)
            return *reinterpret_cast<T*>(scratch_);

        return data[index];
    }

    const T& operator[](size_t index) const
    {
        if(!AccessAllowed() || !data)
            return *reinterpret_cast<const T*>(scratch_);

        return data[index];
    }
};



/**
 * 统一的 Buffer 访问器（薄封装版本）
 *
 * CN: 核心设计理念：
 * 1. 统一访问接口 - 不管底层是 CPUOnly、ReBAR、StagedBuffer 还是 RingBuffer
 * 2. 自动 Map/Unmap - RAII 管理，自动生命周期
 * 3. Dirty 追踪 - 写入自动标记，Commit 时才上传
 * 4. 零中间层 - 直接操作 VertexAttribBuffer，不再需要 VABMap
 *
 * EN: Core design principles:
 * 1. Unified access interface - regardless of CPUOnly, ReBAR, StagedBuffer or RingBuffer
 * 2. Auto Map/Unmap - RAII management, automatic lifecycle
 * 3. Dirty tracking - writes auto-mark, upload only on Commit
 * 4. Zero intermediate layers - direct VertexAttribBuffer access, no VABMap needed
 *
 * 使用示例 / Usage:
 * ```cpp
 * TypedArrayView<VB3f> positions(vab);
 * positions->Write(vec);      // 自动标记 dirty
 * positions.Commit();         // 按需 flush 到 GPU
 * ```
 */
template<typename DataAccessType>
class TypedArrayView:public BufferView
{
private:
     uint32_t buffer_total_count;        ///< 总元素数量 / Total element count
     uint32_t buffer_stride;             ///< 单元素字节数 / Stride in bytes
     hgl::AutoDelete<DataAccessType> data_access;  ///< 数据访问器（自管理生命周期）/ Data accessor
     int32_t element_offset;             ///< 元素偏移(单位:元素) / Element offset
     uint32_t element_count;             ///< 访问元素数量 / Element count
     // 映射基址与脏标记统一由 BufferView 的窗口机制持有：
     // 窗口 = (element_offset*stride, count*stride)，不再自持 mapped_pointer / dirty


    /**
     * CN: 给成员访问器盖上门证
     * EN: Stamp the liveness proof onto the member accessor
     *
     * 访问器持有的是从窗口里取到的裸区间，只有视图能判它生死；不盖证就等于没契约。
     * 非 `BufferViewProof` 派生的访问器（如 `VertexAttribDataAccess` 系）保持原样，
     * 它们的逐方法证明属于 rh4-buffer-consumer-migration。
     */
    void StampProof()
    {
        if constexpr(std::is_base_of_v<BufferViewProof, DataAccessType>)
        {
            if(data_access)
                data_access->SetViewProof(this);
        }
    }

    /**
     * CN: 内部 Map 操作
     * EN: Internal map operation
     */
    void MapInternal()
    {
        if(element_offset < 0)
            element_offset = 0;

        uint32_t count = element_count;
        const uint32_t total = buffer_total_count;

        if(static_cast<uint32_t>(element_offset) >= total)
            return;

        if(count == 0)
            count = total - static_cast<uint32_t>(element_offset);

        if(count == 0)
            return;

        // Byte-offset Map: buffer_stride is element size, multiply to get byte offsets.
        // 窗口状态由 BufferView 保存（同一窗口幂等）。
        if(!MapWindow(static_cast<VkDeviceSize>(element_offset) * buffer_stride,
                      static_cast<VkDeviceSize>(count) * buffer_stride))
            return;

        data_access = DataAccessType::Create(count, GetWindowData());
        if(data_access)
        {
            StampProof();           // 先盖证再交指针，否则访问器这段时间里没有生死判据
            data_access->Begin();
        }
    }

    /**
     * CN: 内部 Unmap 操作
     * EN: Internal unmap operation
     */
    void UnmapInternal()
    {
        // AutoDelete 的赋值语义是「先删旧、再接管新指针」，赋空即释放。
        data_access = nullptr;

        UnmapWindow();
    }

public:

     /**
      * CN: 构造函数
      * EN: Constructor
      * \param vab Buffer 指针 / Buffer pointer
      */
    TypedArrayView(VertexAttribBuffer *vab = nullptr)
        : BufferView()
        , buffer_total_count(vab ? vab->GetCount() : 0)
        , buffer_stride(vab ? vab->GetStride() : 0)
        , data_access(nullptr)
        , element_offset(0)
        , element_count(0)
    {
        SetBuffer(vab);
        if(gpu_buf)
            MapInternal();
    }

    TypedArrayView(VertexAttribBuffer *vab, int32_t offset, uint32_t count)
        : BufferView()
        , buffer_total_count(vab ? vab->GetCount() : 0)
        , buffer_stride(vab ? vab->GetStride() : 0)
        , data_access(nullptr)
        , element_offset(offset)
        , element_count(count)
    {
        SetBuffer(vab);
        if(gpu_buf)
            MapInternal();
    }

    TypedArrayView(IndexBuffer *ibo, int32_t offset, uint32_t count)
        : BufferView()
        , buffer_total_count(ibo ? ibo->GetCount() : 0)
        , buffer_stride(ibo ? ibo->GetStride() : 0)
        , data_access(nullptr)
        , element_offset(offset)
        , element_count(count)
    {
        SetBuffer(ibo);
        if(gpu_buf)
            MapInternal();
    }

    /**
     * CN: 析构函数 - 自动 Unmap
     * EN: Destructor - Auto unmap
     */
    ~TypedArrayView()
    {
        UnmapInternal();
    }

    // 禁止拷贝 / Disable copy
    TypedArrayView(const TypedArrayView&) = delete;
    TypedArrayView& operator=(const TypedArrayView&) = delete;

    TypedArrayView(TypedArrayView &&other) noexcept
        : TypedArrayView()
    {
        *this = static_cast<TypedArrayView &&>(other);
    }

    TypedArrayView &operator=(TypedArrayView &&other) noexcept
    {
        if (this == &other)
            return *this;

        UnmapInternal();
        MoveFrom(static_cast<BufferView &&>(other));
        buffer_total_count = other.buffer_total_count;
        buffer_stride = other.buffer_stride;
        data_access = other.data_access.Finish();   // 转移所有权，析构时不再回收
        StampProof();                               // 搬过来的证还指着被移空的源视图，必须重盖
        element_offset = other.element_offset;
        element_count = other.element_count;
        other.buffer_total_count = 0;
        other.buffer_stride = 0;
        other.element_offset = 0;
        other.element_count = 0;
        return *this;
    }

     /**
      * CN: 绑定到新的 buffer
      * EN: Bind to new buffer
      * \param vab Buffer 指针 / Buffer pointer
      */
    void Bind(VertexAttribBuffer *vab, int32_t offset = 0, uint32_t count = 0)
    {
        UnmapInternal();
        SetBuffer(vab);
        buffer_total_count = vab ? vab->GetCount() : 0;
        buffer_stride = vab ? vab->GetStride() : 0;
        element_offset = offset;
        element_count = count;

        if(gpu_buf)
            MapInternal();
    }

    /**
     * CN: 检查是否有效
     * EN: Check if valid
     *
     * 三个条件缺一不可：窗口在、访问器在、**数据源本身还活着**。
     * 最后一条是 rh4-decouple-access 补的：数据源被销毁（或同址重建）后，
     * 窗口与访问器可能还留着旧指针，只有存活令牌能识别出来。
     */
    bool IsValid() const { return HasWindow() && data_access && IsOwnerAlive(); }
    operator bool() const { return IsValid(); }

    /**
     * CN: 获取数据访问器
     * EN: Get data accessor
     *
     * 数据源已死时返回 nullptr —— 不再把指向已释放缓冲的访问器交出去。
     */
    DataAccessType* Get() { return (data_access && IsOwnerAlive()) ? static_cast<DataAccessType *>(data_access) : nullptr; }
    const DataAccessType* Get() const { return (data_access && IsOwnerAlive()) ? static_cast<const DataAccessType *>(data_access) : nullptr; }

    /**
     * CN: 箭头操作符 - 直接访问数据访问器
     * EN: Arrow operator - direct data accessor access
     *
     * 这里**刻意不判死给 nullptr**：`view->Write(x)` 会立刻对返回值解引用，给空指针等于当场崩。
     * 生死判定下放到访问器自身的入口（`RawDataAccess` 带门证，判死即拒绝并给空/scratch）。
     * `VertexAttribDataAccess` 系还没有门证，那条链的逐方法证明属于 rh4-buffer-consumer-migration。
     */
    DataAccessType* operator->() { return data_access; }
    const DataAccessType* operator->() const { return data_access; }

    /**
     * CN: 隐式转换为原始指针（通过 DataAccessType 的 operator T*()）
     * EN: Implicit conversion to raw pointer (via DataAccessType's operator T*())
     */
    template<typename T = DataAccessType>
    operator typename T::value_type*()
    {
        if(!data_access || !IsOwnerAlive())
            return nullptr;
        return static_cast<typename T::value_type*>(*data_access);
    }

    template<typename T = DataAccessType>
    operator const typename T::value_type*() const
    {
        if(!data_access || !IsOwnerAlive())
            return nullptr;
        return static_cast<const typename T::value_type*>(*data_access);
    }

    /**
     * CN: 标记为 dirty
     * EN: Mark as dirty
     */
    void MarkDirty()
    {
        // MapInternal 时窗口就是本视图的元素范围，直接把窗口标脏交 L2
        // （视图不自持 dirty，消除与 L2 的双记账）
        MarkWindowDirty();
    }

    /**
     * CN: 检查是否 dirty（判死 ⇒ false，不去碰可能已释放的 L2 对象）
     * EN: Check if dirty
     */
    bool IsDirty() const { return AccessAllowed() && gpu_buf ? gpu_buf->IsDirty() : false; }

    /**
     * CN: 包装 Write 方法，自动标记 dirty
     * EN: Wrapped Write method, auto-mark dirty
     */
    template<typename T>
    bool Write(const T& value)
    {
        if(!data_access || !IsOwnerAlive())
            return false;

        bool result = data_access->Write(value);
        if(result)
            MarkDirty();
        return result;
    }

    /**
     * CN: Seek 到指定位置
     * EN: Seek to position
     */
    bool Seek(size_t offset)
    {
        if(!data_access || !IsOwnerAlive())
            return false;
        return data_access->Seek(offset);
    }

    /**
     * CN: 重置到开始位置
     * EN: Reset to beginning
     */
    void Begin()
    {
        if(data_access && IsOwnerAlive())
            data_access->Begin();
    }
};

// 常用类型定义 / Common type definitions
using TypedArrayView1u8  = TypedArrayView<VB1u8>;
using TypedArrayView1i8  = TypedArrayView<VB1i8>;
using TypedArrayView2u8  = TypedArrayView<VB2u8>;
using TypedArrayView2f   = TypedArrayView<VB2f>;
using TypedArrayView2hf  = TypedArrayView<VB2hf>;
using TypedArrayView3f   = TypedArrayView<VB3f>;
using TypedArrayView4f   = TypedArrayView<VB4f>;
using TypedArrayView2i   = TypedArrayView<VB2i>;
using TypedArrayView3i   = TypedArrayView<VB3i>;
using TypedArrayView4i   = TypedArrayView<VB4i>;
using TypedArrayView2i16 = TypedArrayView<VB2i16>;   // RG16i 位置（int16 raw——2D 压缩）
using TypedArrayView2u16 = TypedArrayView<VB2u16>;   // RG16UI 位置（uint16 raw——2D 压缩）

// IndexBuffer 访问器（使用 TypedArrayView + RawDataAccess）
using IndexAccessorU8  = TypedArrayView<RawDataAccess<uint8>>;
using IndexAccessorU16 = TypedArrayView<RawDataAccess<uint16>>;
using IndexAccessorU32 = TypedArrayView<RawDataAccess<uint32>>;

// 单通道原始类型访问器（用于单通道顶点缓冲）
using RawAccessorU8    = TypedArrayView<RawDataAccess<uint8>>;
using RawAccessorI8    = TypedArrayView<RawDataAccess<int8>>;
using RawAccessorU16   = TypedArrayView<RawDataAccess<uint16>>;
using RawAccessorI16   = TypedArrayView<RawDataAccess<int16>>;
using RawAccessorU32   = TypedArrayView<RawDataAccess<uint32>>;
using RawAccessorI32   = TypedArrayView<RawDataAccess<int32>>;
using RawAccessorFloat = TypedArrayView<RawDataAccess<float>>;

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
