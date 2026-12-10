#pragma once

#include<hgl/vk/VK.h>
#include<hgl/vk/VKVertexInputFormat.h>
#include<hgl/core/ResourceHandle.h>

namespace hgl::graph{


/**
* 原始图元数据缓冲区<Br>
* 提供在渲染之前的数据绑定信息
*/
struct GeometryDataBuffer
{
    uint32_t            geometry_id = 0;
    uint32_t            vab_count;
    VkBuffer *          vab_list;
    VertexSemantic *    vab_semantic;       //每个 binding 的顶点语义（Update 按 VIF 填充——SSBO 顶点绑定用）

    // 理论上讲，每个VAB绑定时都是可以指定byte offsets的。但是随后Draw时，又可以指定vertexOffset。
    // 在我们支持的两种draw模式中，一种是每个模型一批VAB，所有VAB的offset都是0。
    // 另一种是使用VDM，为了批量渲染，所有的VAB又必须对齐，所以每个VAB单独指定offset也不可行。

    VkDeviceSize *      vab_offset;         //注意：这里的offset是字节偏移，不是顶点偏移

    IndexBuffer *       ibo;

    /**
     * IBO 的托管访问身份（`BufferTag` 粒度）。与 `ibo` 裸指针同时存在，用途不同：
     * 裸指针只用于立即取值；比较与「还是不是同一块缓冲」必须优先用句柄 ——
     * 指针地址可能被复用，句柄含代际，不会把同址重建的新缓冲认成旧缓冲。
     *
     * VDM / device 直连等非托管路径没有句柄，此时保持无效并退回指针比较；
     * 绝不能由裸指针反推句柄，也不能假设它与本体 `BufferObjectHandle` 相等。
     */
    BufferHandle        ibo_handle;

    VertexDataManager * vdm;             //只是用来区分和比较的，不实际使用

public:

    GeometryDataBuffer(const uint32_t,IndexBuffer *,VertexDataManager *_v=nullptr,
                       BufferHandle _ibo_handle=BufferHandle());
    ~GeometryDataBuffer();

    /**
     * IBO 的**唯一**比较键。
     *
     * 先区分托管 / 非托管：托管按完整身份 `(域名, 槽位, 代际)` 比较，非托管按
     * 观察指针的地址比较。两类**永不**因为地址相同而相等 —— 否则「托管 A = 非托管
     * P」「非托管 P = 托管 B」会让等价关系传递到 A = B，而两者的完整身份并不相同。
     *
     * 指针比较先转成 `uintptr_t`：对指向不同对象的指针使用 `<=>` 只有实现定义的
     * 偏序，不能作为容器排序的严格全序依据。
     */
    static std::strong_ordering CompareIBO(const BufferHandle &left_handle,
                                           const IndexBuffer *left_pointer,
                                           const BufferHandle &right_handle,
                                           const IndexBuffer *right_pointer)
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

        // Compare vdm pointers
        if(vdm && geom_data_buffer.vdm)
        {
            if(auto cmp = vdm <=> geom_data_buffer.vdm; cmp != 0)
                return cmp;
        }
        else if(vdm || geom_data_buffer.vdm)
        {
            return vdm ? std::strong_ordering::greater : std::strong_ordering::less;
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

        // 比较 vdm 指针
        if(vdm != other.vdm)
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
}//namespace hgl::graph


