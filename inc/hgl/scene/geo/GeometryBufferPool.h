#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/GeometryBufferAllocator.h>
#include<hgl/type/RangeAllocator.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/type/ValueArray.h>
#include<hgl/log/Logger.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl
{
    template<typename T> class ManagedArray;
}

namespace hgl::scene{

/**
 * 几何缓冲池——共享顶点属性/索引缓冲的几何封装层。
 *
 * 分层：
 * - 下层 `RangeAllocator`（CMCore）只管理容量、占用区间、对齐与空闲合并，单位为逻辑元素；
 * - 本类按顶点格式创建多个属性流缓冲和索引缓冲，并把区间起点解释为顶点偏移/首索引；
 * - GPU 延迟回收留在本层：由队列提交证据决定何时把区间交还下层。
 *
 * 每个顶点语义（Position/UV/NTB/...）一个 VertexAttribBuffer（大 buffer），所有模型的数据
 * 通过 `AcquireVertexAttribBuffer` 取得区间后写入。模型中顶点偏移为分配区间起点（顶点号，非字节），
 * 渲染时作为 push constant 的 vertex_base（顶点号）传给 SSBO 绘制路径。
 *
 * 顶点偏移计算（顶点缓冲与 SSBO 顶点输入统一语义）：
 * - 顶点缓冲模式（传统 attribute fetch）：硬件自动用 firstVertex + 索引取顶点——
 *   shader 无需任何处理（attribute 已按绝对顶点寻址）。
 * - SSBO 顶点输入模式（MeshShader 方向，stream_* 模块）：
 *   Vulkan 的 gl_VertexIndex（SPIR-V VertexIndex）在 indexed draw 中 =
 *   BaseVertex + index buffer 值（firstVertex 自动含入！）——
 *   shader 直接 data[gl_VertexIndex] 即共享大 buffer 的绝对顶点号，
 *   不要再加 gl_BaseVertex/gl_BaseVertexARB（会双加错位——多对象场景
 *   段偏移≠0 时暴露，RenderDoc 数据铁证：floor 段 0 → IDX 0..3、
 *   cube 段 4 → IDX 4..27、cone 段 28 → IDX 28..40）。
 * - 布局注意：VertexAttribBuffer 数据是紧凑格式（如 vec3 = 12B/顶点）——SSBO 声明必须用
 *   layout(std430, scalar)（GL_EXT_scalar_block_layout）——std430 默认的
 *   vec3 数组 stride 16B 会错位（SimpleCube 顶点混乱的根因）。
 * - 验证教训：单对象（BaseVertex=0）验证通过≠多对象正确——共享池多对象
 *   场景是顶点偏移类 bug 的必测项。
 */
class GeometryBufferPool
{
    OBJECT_LOGGER

    ::hgl::render::vulkan::Device *device;

    /// 顶点/索引缓冲的分配契约（可为空 ⇒ 退回直接向 device 申请）。
    /// 由 `BufferManager` 实现 ⇒ 本层不再认识任何上层模块类型。
    ::hgl::render::vulkan::GeometryBufferAllocator *allocator;

protected:

    GeometryVertexFormat geometry_vertex_format;
          uint      vi_count;       ///<顶点输入流数量

    VkDeviceSize    vab_max_size;   ///<顶点缓冲区分配空间大小(顶点数)
    ::hgl::render::vulkan::VertexAttribBuffer **          vab;            ///<顶点缓冲区列表

    /// 通用分段层：只管理顶点/索引元素区间，不接触 GPU 资源或完成证据。
    RangeAllocator vbo_data_chain; ///<顶点区间
    RangeAllocator ibo_data_chain; ///<索引区间

    /// 索引缓冲的**非拥有观察指针**。所有权按路径分流：
    /// - allocator 路径：`ibo_handle` + `ibo_borrow`（所有权在分配器的句柄表里）；
    /// - device 直连路径：本对象自持裸指针（尚未迁入句柄表，由 R4 承接）。
    ::hgl::render::vulkan::IndexBuffer *   ibo;
    BufferHandle    ibo_handle;     ///<allocator 路径的拥有句柄（device 路径为无效）
    ::hgl::render::vulkan::BufferBorrow    ibo_borrow;     ///<allocator 路径的带租约借用，保证观察指针不悬空

    /// L3-3b：等完成证明才归还的子范围。
    struct PendingRange
    {
        RangeAllocation allocation;
        uint64_t            epoch = 0;
        bool                is_ibo = false;
        /// 该 `epoch` 取自哪个队列的提交序号。不同队列的序号不可比，
        /// 收集时必须校验身份，不能拿 B 队列的水位证明 A 队列的用途。
        ::hgl::render::vulkan::Queue              *queue = nullptr;
    };

    ValueArray<PendingRange> pending_ranges;

    /// L3-3b：退休时钟（渲染目标队列，非拥有）。未绑定时子范围立刻归还。
    ::hgl::render::vulkan::Queue *retire_clock_queue = nullptr;

private:

    /// 共享顶点池只能由 `GeometryManager` 创建与销毁（构造/析构均不对外）。
    /// 业务层通过 `GeometryManager::CreateGeometryBufferPool()` 取得借用指针。
    GeometryBufferPool(::hgl::render::vulkan::Device *dev,const GeometryVertexFormat &gvf);
    GeometryBufferPool(::hgl::render::vulkan::GeometryBufferAllocator *alloc,const GeometryVertexFormat &gvf);
    ~GeometryBufferPool();

    friend class GeometryManager;
    friend class hgl::ManagedArray<GeometryBufferPool>;

public:

          ::hgl::render::vulkan::Device *GetDevice       ()const{return device;}                                     ///<取得GPU设备
    ::hgl::render::vulkan::GeometryBufferAllocator *GetAllocator()const{return allocator;}                                ///<取得缓冲分配器（可为空）

    const GeometryVertexFormat &GetGeometryVertexFormat()const{return geometry_vertex_format;}

    const VkDeviceSize  GetVertexAttribBufferMaxCount  ()const{return vab_max_size;}                                ///<取得顶点属性缓冲区分配的空间最大数量
    const VkDeviceSize  GetVertexAttribBufferCurCount  ()const{return vbo_data_chain.GetStats().allocated;}         ///<取得顶点属性缓冲区当前占用数量

    const ::hgl::render::vulkan::IndexType     GetIndexType      ()const{return ibo?ibo->GetType(): ::hgl::render::vulkan::IndexType::ERR;}         ///<取得索引缓冲区类型
    const VkDeviceSize  GetIndexMaxCount  ()const{return ibo?ibo->GetCount():-1;}                    ///<取得索引缓冲区分配的空间最大数量
    const VkDeviceSize  GetIndexCurCount  ()const{return ibo?ibo_data_chain.GetStats().allocated:-1;} ///<取得索引缓冲区当前占用数量
    const uint          GetVertexAttribBufferStreamCount ()const{return vi_count;}

public:

    bool Init(const VkDeviceSize vbo_size,const VkDeviceSize ibo_size,const ::hgl::render::vulkan::IndexType index_type);

    /// 从通用分段层取得区间句柄；容量不足返回无效句柄。下层不理解 GPU 完成状态。
    RangeAllocation AcquireIB(const VkDeviceSize count);
    RangeAllocation AcquireVertexAttribBuffer(const VkDeviceSize count);

    /// 立即把区间交回通用分段层；句柄不属于本池、已归还或代际已失效时拒绝。
    bool ReleaseIB(const RangeAllocation &);
    bool ReleaseVertexAttribBuffer(const RangeAllocation &);

    /**
     * L3-3b：带完成证据阈值的子范围退休。
     *
     * `Release*` 会把区间**立刻**交回 `RangeAllocator`，下一几何可能马上复用同一段
     * 顶点/索引空间——若旧几何的绘制命令仍在飞，GPU 会读到被覆盖的内容。这里把
     * 区间句柄挂进待回收表，只有 `CollectRetiredRanges(proven_epoch)` 收到
     * `proven_epoch >= retire_epoch` 的证明后才真正归还。
     *
     * `retire_epoch` 是「覆盖该范围的最后一条用途所对应的提交序号」；调用方必须在
     * 该范围**不再可能被新命令引用**之后取样（几何已销毁/命令已收口），
     * 并把设备侧已证明完成的水位线喂给收集入口。
     *
     * 没有可用证据时不得调用这两个入口（行为退化为立刻复用）。
     */
    bool RetireIB(const RangeAllocation &, uint64_t retire_epoch);
    bool RetireVertexAttribBuffer(const RangeAllocation &, uint64_t retire_epoch);

    /// 归还所有 `retire_epoch <= proven_epoch` 的子范围；返回真正归还数量。
    uint32_t CollectRetiredRanges(uint64_t proven_epoch);

    /**
     * L3-3b：绑定退休时钟（渲染目标队列，与纹理/几何注册表同一 `Queue`）。
     *
     * 绑定后：
     *   · 新几何的共享池子范围在销毁时按 `GetRetireEpoch()`（当前提交序号）推迟归还；
     *   · `AcquireIB/AcquireVertexAttribBuffer` 在下一次分配前先按已证明水位线回收，
     *     因此「复用」永远晚于「覆盖该范围的提交被证明完成」；
     *   · 待退休项记录取样时的队列身份，收集时只放行同一队列、且水位已覆盖的项
     *     （`CollectRetiredRanges(UINT64_MAX)` 例外：那是设备静默已证明的终局排空）。
     * 未绑定时退回立刻归还（无证据来源，不假装安全），并由关闭静默点统一清理。
     * 生产路径由 `GeometryManager::CreateGeometryBufferPool` 继承模块级时钟。
     */
    void SetRetireClockQueue(::hgl::render::vulkan::Queue *queue){retire_clock_queue=queue;}
    ::hgl::render::vulkan::Queue *GetRetireClockQueue()const{return retire_clock_queue;}

    /// 当前提交序号（未绑定时钟 ⇒ `UINT64_MAX`，表示「没有可用阈值」）。
    uint64_t GetRetireEpoch()const;

    /// 已证明完成的提交水位线（未绑定时钟 ⇒ 0，调用方据此不收）。
    uint64_t GetProvenCompletedEpoch()const;

    /// 当前挂起、尚未归还的子范围数量（诊断/测试）。
    uint32_t PendingRangeCount() const;

    ::hgl::render::vulkan::IndexBuffer *GetIBO(){return ibo;}
    ::hgl::render::vulkan::VertexAttribBuffer *GetVertexAttribBuffer(const uint index){return vab[index];}
};//class GeometryBufferPool
}//namespace hgl::scene
