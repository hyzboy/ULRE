#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKVertexInputFormat.h>
#include<hgl/core/ResourceHandle.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene{


/**
* 原始图元数据缓冲区<Br>
* 提供在渲染之前的数据绑定信息
*/
struct GeometryDataBuffer
{
    uint32_t            geometry_id = 0;
    uint32_t            vab_count;
    VkBuffer *          vab_list;
    ::hgl::render::VertexSemantic *    vab_semantic;       //每个 binding 的顶点语义（Update 按 VIF 填充——SSBO 顶点绑定用）

    // 理论上讲，每个VertexAttribBuffer绑定时都是可以指定byte offsets的。但是随后Draw时，又可以指定vertexOffset。
    // 在我们支持的两种draw模式中，一种是每个模型一批VertexAttribBuffer，所有VertexAttribBuffer的offset都是0。
    // 另一种是使用GeometryBufferPool，为了批量渲染，所有的VertexAttribBuffer又必须对齐，所以每个VertexAttribBuffer单独指定offset也不可行。

    VkDeviceSize *      vab_offset;         //注意：这里的offset是字节偏移，不是顶点偏移

private:

    /**
     * 非托管路径的观察指针（fix-ibo-encapsulation）。
     *
     * **私有化**：借用窗口之外不得读写它，否则「窗口外的悬垂地址」只需一个
     * `buffer.ibo = ...` 就能重新出现。写入只允许发生在构造与 `Update()` 这两处
     * （同一翻译单元内，且都必须走 `WindowPointer`），读取只经
     * `GetUnmanagedIBO()`：托管路径（`ibo_handle` 有效）恒返回 `nullptr`。
     */
    ::hgl::render::vulkan::IndexBuffer *       ibo;

public:
    /**
     * 索引缓冲的托管访问身份（`BufferTag` 粒度）。与 `ibo` 裸指针同时存在，用途不同：
     * 裸指针只用于立即取值；比较与「还是不是同一块缓冲」必须优先用句柄 ——
     * 指针地址可能被复用，句柄含代际，不会把同址重建的新缓冲认成旧缓冲。
     *
     * GeometryBufferPool / device 直连等非托管路径没有句柄，此时保持无效并退回指针比较；
     * 绝不能由裸指针反推句柄，也不能假设它与本体 `BufferObjectHandle` 相等。
     */
    BufferHandle        ibo_handle;

    /**
     * **借用窗口**（c43a-primitive-ibo-window）。
     *
     * 上一段的 `ibo` 只在**构造/刷新这一次调用内**有意义。跨帧能保证的只有两件事：
     *   · `ibo_handle` 的身份（可拿去 `BufferManager` 重新解析/借用）；
     *   · 托管路径的载荷由 `GeometryDataPrivateBufferBM::ibo_borrow` 保活 ——
     *     `DestroyIBO()` 先 `ibo_borrow.Reset()`，载荷随即可能被退休环回收。
     *
     * 因此本结构体遵守一条硬规则：**有托管句柄就不存裸指针**。
     * 有句柄时裸指针必然不会被任何比较或取值用到（`CompareIBO` 走身份分支），
     * 留着它只会留下一个「借用窗口之外仍然存在」的悬垂地址。需要索引缓冲的代码
     * 一律走 `Geometry::GetIBO()`（每次经 `ibo_borrow` 重新取得）或经句柄重解析。
     *
     * 非托管路径（`ibo_handle` 无效）原样保留裸指针：那里没有别的身份可用。
     */
    static ::hgl::render::vulkan::IndexBuffer *WindowPointer(::hgl::render::vulkan::IndexBuffer *ib, const BufferHandle &handle)
    {
        return handle.IsValid() ? nullptr : ib;
    }

    /// 本缓冲的索引缓冲是否由托管身份表达（此时 `ibo` 必为空）
    bool HasManagedIBO() const { return ibo_handle.IsValid(); }

    /**
     * 非托管路径的索引缓冲观察指针。
     *
     * 托管路径恒为 `nullptr`（地址不允许在借用窗口之外存在）；需要索引缓冲的代码
     * 必须走 `Geometry::GetIBO()` 重新借用，或按 `ibo_handle` 重解析。
     */
    ::hgl::render::vulkan::IndexBuffer *GetUnmanagedIBO() const { return ibo; }

    GeometryBufferPool * pool;             //只是用来区分和比较的，不实际使用

public:

    GeometryDataBuffer(const uint32_t,::hgl::render::vulkan::IndexBuffer *,GeometryBufferPool *_v=nullptr,
                       BufferHandle _ibo_handle=BufferHandle());
    ~GeometryDataBuffer();

    /**
     * 索引缓冲的**唯一**比较键。
     *
     * 先区分托管 / 非托管：托管按完整身份 `(域名, 槽位, 代际)` 比较，非托管按
     * 观察指针的地址比较。两类**永不**因为地址相同而相等 —— 否则「托管 A = 非托管
     * P」「非托管 P = 托管 B」会让等价关系传递到 A = B，而两者的完整身份并不相同。
     *
     * 指针比较先转成 `uintptr_t`：对指向不同对象的指针使用 `<=>` 只有实现定义的
     * 偏序，不能作为容器排序的严格全序依据。
     */
    static std::strong_ordering CompareIBO(const BufferHandle &left_handle,
                                           const ::hgl::render::vulkan::IndexBuffer *left_pointer,
                                           const BufferHandle &right_handle,
                                           const ::hgl::render::vulkan::IndexBuffer *right_pointer)
    {
        const bool left_managed  = left_handle.IsValid();
        const bool right_managed = right_handle.IsValid();

        if(left_managed != right_managed)
            return left_managed ? std::strong_ordering::greater
                                : std::strong_ordering::less;

        if(left_managed)
        {
            if(left_handle.Domain() != right_handle.Domain())
                return left_handle.Domain() < right_handle.Domain()
                       ? std::strong_ordering::less : std::strong_ordering::greater;

            if(left_handle.Index() != right_handle.Index())
                return left_handle.Index() < right_handle.Index()
                       ? std::strong_ordering::less : std::strong_ordering::greater;

            if(left_handle.Generation() != right_handle.Generation())
                return left_handle.Generation() < right_handle.Generation()
                       ? std::strong_ordering::less : std::strong_ordering::greater;

            return std::strong_ordering::equal;
        }

        const uintptr_t left_address  = reinterpret_cast<uintptr_t>(left_pointer);
        const uintptr_t right_address = reinterpret_cast<uintptr_t>(right_pointer);

        if(left_address != right_address)
            return left_address < right_address
                   ? std::strong_ordering::less : std::strong_ordering::greater;

        return std::strong_ordering::equal;
    }

    std::strong_ordering operator<=>(const GeometryDataBuffer &geom_data_buffer)const
    {
        if(auto cmp = geometry_id <=> geom_data_buffer.geometry_id; cmp != 0)
            return cmp;

        ptrdiff_t off;

        // Compare pool pointers
        if(pool && geom_data_buffer.pool)
        {
            if(auto cmp = pool <=> geom_data_buffer.pool; cmp != 0)
                return cmp;
        }
        else if(pool || geom_data_buffer.pool)
        {
            return pool ? std::strong_ordering::greater : std::strong_ordering::less;
        }

        // Compare vab_count
        if(auto cmp = vab_count <=> geom_data_buffer.vab_count; cmp != 0)
            return cmp;

        // Compare vab_list arrays
        if(auto cmp = mem_compare(vab_list, geom_data_buffer.vab_list, vab_count); cmp != 0)
            return cmp <=> 0;

        // Compare vab_offset arrays
        if(auto cmp = mem_compare(vab_offset, geom_data_buffer.vab_offset, vab_count); cmp != 0)
            return cmp <=> 0;

        return CompareIBO(ibo_handle, ibo,
                          geom_data_buffer.ibo_handle, geom_data_buffer.ibo);
    }


    /**
     * 相等比较运算符
     * @param other 要比较的另一个 GeometryDataBuffer
     * @return 如果两个对象的所有成员都相等，返回 true；否则返回 false
     */
    bool operator==(const GeometryDataBuffer &other) const
    {
        if(geometry_id != other.geometry_id)
            return false;

        // 比较 pool 指针
        if(pool != other.pool)
            return false;

        // 比较 vab_count
        if(vab_count != other.vab_count)
            return false;

        // 比较 vab_list 数组
        if(mem_compare(vab_list, other.vab_list, vab_count) != 0)
            return false;

        // 比较 vab_offset 数组
        if(mem_compare(vab_offset, other.vab_offset, vab_count) != 0)
            return false;

        return CompareIBO(ibo_handle, ibo, other.ibo_handle, other.ibo) == 0;
    }

    /**
     * 不相等比较运算符
     * @param other 要比较的另一个 GeometryDataBuffer
     * @return 如果两个对象的任何成员不相等，返回 true；否则返回 false
     */
    bool operator!=(const GeometryDataBuffer &other) const
    {
        return !(*this == other);
    }

    bool Update(const Geometry *);
};//struct GeometryDataBuffer
}//namespace hgl::scene


