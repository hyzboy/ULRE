#include<hgl/log/LogModules.h>
#include<hgl/scene/geo/VKGeometryData.h>
#include<hgl/scene/geo/detail/GeometryDataLifecycleAccess.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/scene/geo/GeometryBufferPool.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/core/ResourceHolderRights.h>



namespace hgl::scene{

GeometryData::GeometryData(const GeometryVertexFormat &gvf,const uint32_t vc)
{
    geometry_vertex_format=gvf;

    vertex_count=vc;
    index_count=0;

    vab_list.resize(geometry_vertex_format.GetCount(),nullptr);

    ibo=nullptr;
}

GeometryData::~GeometryData()
{
    // 注意：这里并不释放 VertexAttribBuffer，在派生类中释放
}

const uint32_t GeometryData::GetVertexAttribBufferCount()const
{
    return geometry_vertex_format.GetCount();
}

const int GeometryData::GetVertexAttribBufferIndex(const ::hgl::render::VertexSemantic semantic) const
{
    if(semantic==::hgl::render::VertexSemantic::Unknown)
        return -1;

    const uint32_t count=geometry_vertex_format.GetCount();

    for(uint32_t i=0;i<count;i++)
    {
        const GeometryVertexAttributeFormat *attribute=geometry_vertex_format.Get(i);

        if(attribute&&attribute->semantic==semantic)
            return int(i);
    }

    return -1;
}

int GeometryData::DeclareVertexAttribute(const ::hgl::render::VertexSemantic semantic,const VkFormat format,const uint8_t vec_size,const uint32_t stride)
{
    if(semantic==::hgl::render::VertexSemantic::Unknown||format==VK_FORMAT_UNDEFINED)
        return -1;

    const int exist_index=GetVertexAttribBufferIndex(semantic);
    if(exist_index>=0)
    {
        const GeometryVertexAttributeFormat *attribute=geometry_vertex_format.Get(exist_index);

        if(!attribute)
            return -1;

        if(attribute->format!=format)
            return -1;

        return exist_index;
    }

    if(!geometry_vertex_format.Add(semantic,format,vec_size,stride))
        return -1;

    vab_list.push_back(nullptr);
    return int(vab_list.size()-1);
}

int GeometryData::DeclareVertexAttribute(const ::hgl::render::vulkan::VertexInputFormat *vif)
{
    if(!vif)
        return -1;

    return DeclareVertexAttribute(vif->semantic,vif->format,uint8_t(vif->vec_size),uint32_t(vif->stride));
}

bool GeometryData::CreateAllVertexAttribBuffers(const AnsiString &geometry_name)
{
    const uint32_t count=GetVertexAttribBufferCount();

    for(uint32_t i=0;i<count;i++)
    {
        if(vab_list[i])continue;

        const GeometryVertexAttributeFormat *attribute=geometry_vertex_format.Get(i);
        if(!attribute)
            return false;

        const char *semantic_name=::hgl::render::GetVertexSemanticName(attribute->semantic);
        const AnsiString semantic_tag=semantic_name?semantic_name:"Unknown";
        AnsiString vab_name = geometry_name + ":" + semantic_tag;
        vab_list[i]=CreateVertexAttribBuffer(i,attribute->format,nullptr,vab_name);

        if(!vab_list[i])
            return(false);
    }

    return(true);
}

::hgl::render::vulkan::VertexAttribBuffer *GeometryData::GetVertexAttribBuffer(const int index)const
{
    if(index<0||index>=int(vab_list.size()))return(nullptr);

    return vab_list[index];
}

::hgl::render::vulkan::VertexAttribBuffer *GeometryData::GetVertexAttribBuffer(const ::hgl::render::VertexSemantic semantic)const
{
    const int index=GetVertexAttribBufferIndex(semantic);

    if(index<0||index>=int(vab_list.size()))
        return(nullptr);

    return vab_list[index];
}

::hgl::render::vulkan::VertexAttribBuffer *GeometryData::InitVertexAttribBuffer(const int vab_index,const void *data,const AnsiString &name)
{
    if(vab_index<0||vab_index>=int(vab_list.size()))
        return(nullptr);

    const GeometryVertexAttributeFormat *attribute=geometry_vertex_format.Get(vab_index);

    if(!attribute)return(nullptr);

    if(!vab_list[vab_index])
    {
        vab_list[vab_index]=CreateVertexAttribBuffer(vab_index,attribute->format,data,name);

        if(!vab_list[vab_index])
            return(nullptr);
    }
    else
    {
        vab_list[vab_index]->Write(data, vertex_count);
    }

    return vab_list[vab_index];
}

::hgl::render::vulkan::IndexBuffer *GeometryData::InitIBO(const int ic,::hgl::render::vulkan::IndexType it,const AnsiString &name)
{
    if(ibo)
    {
        DestroyIBO();

        // 旧索引缓冲没能退休（设备未静默 / 仍有别的借用）⇒ 绝不覆盖观察指针去建新的：
        // 那会让旧缓冲失去唯一的退休入口。fail-closed：本次重建失败，调用方可重试。
        if(ibo)
            return(nullptr);
    }

    ibo=CreateIndexBuffer(ic,it,name);

    if(!ibo)
        return(nullptr);

    index_count=ic;

    return(ibo);
}

void GeometryData::UnmapAll()
{
    // VertexAttribBuffer/索引缓冲访问已由 TypedArrayView 自动管理
}

namespace
{
    /**
    * 直接使用VulkanDevice创建VertexAttribBuffer/索引缓冲,并在释构时释放
    */
    class GeometryDataPrivateBuffer:public GeometryData
    {
        ::hgl::render::vulkan::Device *device;
        ::hgl::render::vulkan::BufferAllocPolicy policy;

    public:

        int32_t  GetVertexOffset ()const override{return 0;}
        uint32_t GetFirstIndex   ()const override{return 0;}

        GeometryBufferPool * GetGeometryBufferPool()const override{return nullptr;}                           ///<取得顶点数据管理器

    public:

        GeometryDataPrivateBuffer(::hgl::render::vulkan::Device *dev,const GeometryVertexFormat &gvf,const uint32_t vc,::hgl::render::vulkan::BufferAllocPolicy p):GeometryData(gvf,vc)
        {
            device=dev;
            policy=p;
        }

        ~GeometryDataPrivateBuffer() override
        {
            for(::hgl::render::vulkan::VertexAttribBuffer *vab:vab_list)
            {
                if(vab)
                    ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(vab);
            }

            DestroyIBO();
        }

        ::hgl::render::vulkan::IndexBuffer *CreateIndexBuffer(const uint32_t ic,const ::hgl::render::vulkan::IndexType &it,const AnsiString &name) override
        {
            if(!device)return(nullptr);

            return device->CreateIndexBuffer(::hgl::render::vulkan::ObjectNameBuilder(name),it,ic,nullptr,policy);
        }

        /// device 直连路径：本对象自持所有权（尚未迁入句柄表，由 R4 承接）。
        void DestroyIBO() override
        {
            if(ibo)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(ibo);
            ibo=nullptr;
        }

        ::hgl::render::vulkan::VertexAttribBuffer *CreateVertexAttribBuffer(const int vab_index,const VkFormat format,const void *data,const AnsiString &name) override
        {
            if(!device)return(nullptr);

            return device->CreateVertexAttribBuffer(::hgl::render::vulkan::ObjectNameBuilder(name),format,vertex_count,data,policy);
        }
    };//class GeometryDataPrivateBuffer:public GeometryData

    /**
    * 使用BufferManager创建VertexAttribBuffer/索引缓冲,并在析构时通过BufferManager释放
    */
    class GeometryDataPrivateBufferBM:public GeometryData
    {
        BufferManager *buffer_manager;
        ::hgl::render::vulkan::BufferAllocPolicy policy;

        BufferHandle ibo_handle;    ///<索引缓冲的拥有句柄（所有权在 BufferManager 的句柄表里）
        ::hgl::render::vulkan::BufferBorrow ibo_borrow;    ///<带租约借用，保证基类的观察指针不悬空
        ResourceHolderShare<BufferTag> ibo_share; ///<共享使用权益：仍在用 ⇒ 不得全局退休

        /**
         * VertexAttribBuffer 的装配期保活份额。
         *
         * 几何把每路顶点缓冲的设备地址写进 `MeshDrawParams`，GPU 按 BDA 直接寻址；
         * 这条访问路径在 CPU 侧**无法逐命令枚举**（尤其 GPU-driven 间接绘制）。
         * 因此这里在装配期（写入行参数时）对每个 VertexAttribBuffer 取得一份份额：只要几何仍是
         * Active、行里的地址还可能被读到，退休就阻塞在这份 CPU 权益上。
         *
         * 索引与 `vab_index` 同序；固定容量与顶点语义数同量级，超限即拒绝创建，
         * 不发布一个没有保活证明的 BDA 缓冲。
         */
        static constexpr int kMaxHeldVAB = 8;
        ResourceHolderShare<BufferTag> vab_shares[kMaxHeldVAB];

    public:

        int32_t  GetVertexOffset ()const override{return 0;}
        uint32_t GetFirstIndex   ()const override{return 0;}

        GeometryBufferPool * GetGeometryBufferPool()const override{return nullptr;}                           ///<取得顶点数据管理器

    public:

        GeometryDataPrivateBufferBM(BufferManager *bm,const GeometryVertexFormat &gvf,const uint32_t vc,::hgl::render::vulkan::BufferAllocPolicy p):GeometryData(gvf,vc)
        {
            buffer_manager=bm;
            policy=p;
        }

        ~GeometryDataPrivateBufferBM() override
        {
            // VertexAttribBuffer 仍走旧的 `rm_buffers` 路径（R4 `rh4-buffer-refs` 范围）。它没有实例代与
            // 行池闸门语义，安全性靠关闭顺序：GraphicsContext 在 RetireResources 段（设备级
            // 静默已证明）之后才 `geometry_asset_registry_.Clear()`，而 `BufferManager` 作为
            // module_manager 持有的模块活到更晚。这里只做置空 + 空判，避免半途失败二次 release。
            for(::hgl::render::vulkan::VertexAttribBuffer *&vab:vab_list)
            {
                if(vab && buffer_manager)
                {
                    // 先归还装配期保活份额（关闭「GPU 仍可能按 BDA 读取」），再请求
                    // 释放；次序颠倒会让 Release 在份额仍被持有时被阻塞或提前销毁。
                    for(int i=0;i<kMaxHeldVAB;++i)
                    {
                        if(vab_shares[i].IsValid()
                           && vab_shares[i].GetHandle()==vab->GetHandle())
                        {
                            const HolderReleaseStatus st=vab_shares[i].Release();

                            // 非拥有者线程的显式归还仍是契约违反（责任保留在份额里），
                            // 但析构路径会把责任记入孤儿环；两者都必须可诊断，不能静默。
                            if(st==HolderReleaseStatus::WrongThread)
                            {
                                MLogErrorF(SceneGeo,"[GeometryDataPrivateBufferBM] VAB 份额归还越界，责任仍在份额中");
                            }
                            else if(st==HolderReleaseStatus::Orphaned)
                            {
                                MLogWarningF(SceneGeo,"[GeometryDataPrivateBufferBM] VAB 份额已由孤儿环接管");
                            }
                        }
                    }

                    // 析构是最后一次请求：`Failed` 表示责任仍在调用方，必须显式
                    // 记录，不能假装已释放。
                    if(buffer_manager->ReleaseByHandle(vab->GetHandle(), vab->GetBufferKind(), "geometry-vab")==BufferReleaseStatus::Failed)
                        MLogErrorF(SceneGeo,"[GeometryDataPrivateBufferBM] VAB 释放未被受理，责任仍在本对象");
                }
                vab = nullptr;
            }

            DestroyIBO();
        }

        ::hgl::render::vulkan::IndexBuffer *CreateIndexBuffer(const uint32_t ic,const ::hgl::render::vulkan::IndexType &it,const AnsiString &name) override
        {
            if(!buffer_manager)return(nullptr);

            ibo_handle=buffer_manager->CreateIndexBuffer(::hgl::render::vulkan::ObjectNameBuilder(name),it,ic,nullptr,policy);

            if(!ibo_handle.IsValid())
                return(nullptr);

            // 已挂共享权益注册表时，没有份额就不得认为「这块缓冲可以被全局退休」：
            // 取得失败 ⇒ 撤销本次创建，而不是留一个无法被准入保护的句柄。
            //
            // 撤销同样受「责任唯一」约束：只有释放请求被受理（Released/Accepted）
            // 才能清空句柄；`Failed` 表示一字未改，句柄必须留下，由析构/下一次
            // 重建继续承担，绝不能顺手丢掉唯一的退休入口。
            if(buffer_manager->GetBufferHolders()
               &&!buffer_manager->AcquireBufferShare(ibo_handle,ibo_share))
            {
                if(buffer_manager->ReleaseIBO(ibo_handle)!=BufferReleaseStatus::Failed)
                    ibo_handle=BufferHandle();
                return(nullptr);
            }

            ibo_borrow=buffer_manager->BorrowIBO(ibo_handle);

            if(!ibo_borrow.IsValid())
            {
                // 借用失败：份额与句柄都必须在这里明确回滚，不能留半状态。
                if(ibo_share.IsValid())
                {
                    const HolderReleaseStatus st=ibo_share.Release();

                    if(st==HolderReleaseStatus::WrongThread)
                    {
                        MLogErrorF(SceneGeo,"[GeometryDataPrivateBufferBM] IBO 回滚归还越界，责任仍在份额中");
                    }
                    else if(st==HolderReleaseStatus::Orphaned)
                    {
                        MLogWarningF(SceneGeo,"[GeometryDataPrivateBufferBM] IBO 回滚归还已由孤儿环接管");
                    }
                }

                if(buffer_manager->ReleaseIBO(ibo_handle)!=BufferReleaseStatus::Failed)
                    ibo_handle=BufferHandle();
                return(nullptr);
            }

            return static_cast<::hgl::render::vulkan::IndexBuffer *>(ibo_borrow.Get());
        }

        BufferHandle GetIBOHandle()const override{return ibo_handle;}

        /// 先归还借用再请求释放：次序颠倒会让 ReleaseSlot 只置失效并推迟销毁，
        /// 而基类的观察指针会在借用仍有效时被当成已销毁 —— 这正是要消除的缺陷。
        ///
        /// rhp-buffer-retire：释放**只在设备静默已证明时**才成功。未静默 ⇒ 返回
        /// Failed 且句柄仍活，这里就**保留句柄与观察指针**，等静默点重试；绝不
        /// 提前置空（那会让一块仍在飞的缓冲失去唯一的退休入口，变成永久泄漏）。
        void DestroyIBO() override
        {
            ibo_borrow.Reset();

            // 顺序即语义：先归还份额（关闭「仍在用」），再请求释放；份额最后一份的
            // 归还只会留下待交接记录，真正的销毁仍由退休环与提交凭据裁决。
            if(ibo_share.IsValid())
            {
                const HolderReleaseStatus share_status=ibo_share.Release();

                // 显式归还被拒 ⇒ 份额仍有效、责任仍在本对象，不能继续摘句柄。
                if(share_status==HolderReleaseStatus::HandoffDeferred)
                    return;

                if(share_status==HolderReleaseStatus::WrongThread)
                {
                    MLogErrorF(SceneGeo,"[GeometryDataPrivateBufferBM] IBO 份额归还越界，保留句柄与观察指针");
                    return;
                }

                if(share_status==HolderReleaseStatus::Orphaned)
                    MLogWarningF(SceneGeo,"[GeometryDataPrivateBufferBM] IBO 份额已由孤儿环接管");
            }

            if(buffer_manager && ibo_handle.IsValid())
            {
                const BufferReleaseStatus status=buffer_manager->ReleaseIBO(ibo_handle);

                // Failed = 一字未改（未登记/无权威）：保留句柄与观察指针，
                // 让仍存活的对象在静默点或下一次重建时重试；绝不当成已释放。
                if(status==BufferReleaseStatus::Failed)
                    return;
            }

            ibo_handle=BufferHandle();
            ibo=nullptr;
        }

        ::hgl::render::vulkan::VertexAttribBuffer *CreateVertexAttribBuffer(const int vab_index,const VkFormat format,const void *data,const AnsiString &name) override
        {
            if(!buffer_manager)return(nullptr);
            if(vab_index<0||vab_index>=kMaxHeldVAB)
            {
                MLogErrorF(SceneGeo,"[GeometryDataPrivateBufferBM] 顶点语义超出保活槽位，拒绝创建 VAB");
                return(nullptr);
            }

            ::hgl::render::vulkan::VertexAttribBuffer *vab=buffer_manager->CreateVertexAttribBuffer(::hgl::render::vulkan::ObjectNameBuilder(name),format,vertex_count,data,policy);

            if(!vab)
                return(nullptr);

            // 装配期保活：地址一旦写进行参数，GPU 就可能按 BDA 读取。取不到份额
            // 就等于无法阻止这块缓冲被全局退休，因此拒绝发布并回滚本次创建。
            if(buffer_manager->GetBufferHolders())
            {
                ResourceHolderShare<BufferTag> share;

                if(!buffer_manager->AcquireBufferShare(vab->GetHandle(),share))
                {
                    MLogErrorF(SceneGeo,"[GeometryDataPrivateBufferBM] VAB 份额取得失败，拒绝发布: {}",
                              name.c_str());

                    if(buffer_manager->ReleaseByHandle(vab->GetHandle(), vab->GetBufferKind(), "geometry-vab")==BufferReleaseStatus::Failed)
                        MLogErrorF(SceneGeo,"[GeometryDataPrivateBufferBM] VAB 回滚未被受理，责任仍在本对象");

                    return(nullptr);
                }

                vab_shares[vab_index]=std::move(share);
            }

            return vab;
        }
    };//class GeometryDataPrivateBufferBM:public GeometryData

    /**
    * 使用GeometryBufferPool分配VertexAttribBuffer/索引缓冲，在本类析构时归还数据
    */
    class GeometryDataPool:public GeometryData
    {
        GeometryBufferPool *pool;

        RangeAllocation ib_allocation;
        RangeAllocation vab_allocation;

        /// L3-3b：覆盖本对象子范围最后一条用途的提交序号；`UINT64_MAX` 表示
        /// 创建方没有提供证据来源（退化为立刻归还，与既有行为一致）。
        uint64_t retire_epoch;

    public:

        /**
         * 构造期取得的子范围是否完整（L3-3a）。
         *
         * `AcquireVertexAttribBuffer` 在池满时返回无效句柄；此时对象仍被构造出来，但任何
         * 偏移查询都不可用。工厂必须据此丢弃对象，不能把「没有子范围」的对象
         * 当成有效资源发布。
         */
        bool HasSubranges() const { return pool != nullptr && vab_allocation.IsValid(); }

        int32_t             GetVertexOffset ()const override{return vab_allocation.IsValid() ? static_cast<int32_t>(vab_allocation.GetOffset()) : 0;}
        uint32_t            GetFirstIndex   ()const override{return ib_allocation.IsValid() ? static_cast<uint32_t>(ib_allocation.GetOffset()) : 0u;}
        GeometryBufferPool * GetGeometryBufferPool          ()const override{return pool;}                           ///<取得顶点数据管理器

    public:

        GeometryDataPool(GeometryBufferPool *_pool,const GeometryVertexFormat &gvf,const uint32_t vc,
                        const uint64_t epoch)
            :GeometryData(gvf,vc),retire_epoch(epoch)
        {
            pool=_pool;

            if(_pool)
                vab_allocation=_pool->AcquireVertexAttribBuffer(vc);

            if(!vab_allocation.IsValid())
                MLogErrorF(SceneGeo,"[GeometryDataPool] VAB 子范围取得失败（池满或 GeometryBufferPool 无效），资源不可发布");
        }

        ~GeometryDataPool() override
        {
            if(!pool)
                return;

            // L3-3b：有完成证据阈值时推迟归还，避免在飞绘制读到被新几何覆盖的区间；
            // 没有证据来源（UINT64_MAX）时维持立刻归还，行为与历史一致。
            // 阈值在这里取样（销毁时刻 = 该范围不再可能被新命令引用的最早时刻）。
            uint64_t epoch = retire_epoch;
            if(epoch == UINT64_MAX)
                epoch = pool->GetRetireEpoch();

            const bool defer = (epoch != UINT64_MAX);

            if(ib_allocation.IsValid())
            {
                const bool ok = defer ? pool->RetireIB(ib_allocation,epoch)
                                      : pool->ReleaseIB(ib_allocation);
                if(!ok)
                    MLogErrorF(SceneGeo,"[GeometryDataPool] IB 子范围归还未被受理");

                ib_allocation=RangeAllocation();
            }

            if(vab_allocation.IsValid())
            {
                const bool ok = defer ? pool->RetireVertexAttribBuffer(vab_allocation,epoch)
                                      : pool->ReleaseVertexAttribBuffer(vab_allocation);
                if(!ok)
                    MLogErrorF(SceneGeo,"[GeometryDataPool] VAB 子范围归还未被受理");

                vab_allocation=RangeAllocation();
            }
        }

        ::hgl::render::vulkan::IndexBuffer *CreateIndexBuffer(const uint32_t ic,const ::hgl::render::vulkan::IndexType &it,const AnsiString &/*name*/) override
        {
            if(!pool)
                return(nullptr);

            if(!ib_allocation.IsValid())
            {
                ib_allocation=pool->AcquireIB(ic);

                if(!ib_allocation.IsValid())
                    return(nullptr);
            }

            return pool->GetIBO();
        }

        /// GeometryBufferPool 的索引缓冲由多个几何共享，本对象只持有区间句柄，**不拥有**缓冲。
        /// 因此这里只断开观察指针，真正的归还发生在析构的 `ReleaseIB(ib_allocation)`。
        void DestroyIBO() override
        {
            ibo=nullptr;
        }

        ::hgl::render::vulkan::VertexAttribBuffer *CreateVertexAttribBuffer(const int vab_index,const VkFormat format,const void *data,const AnsiString &name) override
        {
            if(!pool || !vab_allocation.IsValid())
                return(nullptr);

            ::hgl::render::vulkan::VertexAttribBuffer *vab=pool->GetVertexAttribBuffer(vab_index);

            if(!vab)return(nullptr);

            if(data)
                vab->Write(data,vab_allocation.GetOffset(),vertex_count);

            return vab;
        }
    };//class GeometryDataPool:public GeometryData
}//namespace

GeometryData *CreateGeometryData(::hgl::render::vulkan::Device *dev,const GeometryVertexFormat &gvf,const uint32_t vc)
{
    if(!dev)return(nullptr);
    if(vc<=0)return(nullptr);
    if(gvf.GetCount()==0)return(nullptr);

    // TODO: Route VertexAttribBuffer/索引缓冲creation through BufferManager while keeping GeometryData API stable.
    return(new GeometryDataPrivateBuffer(dev,gvf,vc,::hgl::render::vulkan::BufferAllocPolicy::GPUOnly));
}

GeometryData *CreateGeometryData(::hgl::render::vulkan::Device *dev,const GeometryVertexFormat &gvf,const uint32_t vc,::hgl::render::vulkan::BufferAllocPolicy policy)
{
    if(!dev)return(nullptr);
    if(vc<=0)return(nullptr);
    if(gvf.GetCount()==0)return(nullptr);

    // TODO: Route VertexAttribBuffer/索引缓冲creation through BufferManager while keeping GeometryData API stable.
    return(new GeometryDataPrivateBuffer(dev,gvf,vc,policy));
}

GeometryData *CreateGeometryData(BufferManager *bm,const GeometryVertexFormat &gvf,const uint32_t vc)
{
    if(!bm)return(nullptr);
    if(vc<=0)return(nullptr);
    if(gvf.GetCount()==0)return(nullptr);

    return(new GeometryDataPrivateBufferBM(bm,gvf,vc,::hgl::render::vulkan::BufferAllocPolicy::GPUOnly));
}

GeometryData *CreateGeometryData(BufferManager *bm,const GeometryVertexFormat &gvf,const uint32_t vc,::hgl::render::vulkan::BufferAllocPolicy policy)
{
    if(!bm)return(nullptr);
    if(vc<=0)return(nullptr);
    if(gvf.GetCount()==0)return(nullptr);

    return(new GeometryDataPrivateBufferBM(bm,gvf,vc,policy));
}

GeometryData *CreateGeometryData(GeometryBufferPool *pool,const GeometryVertexFormat &gvf,const uint32_t vc)
{
    return CreateGeometryData(pool,gvf,vc,UINT64_MAX);
}

GeometryData *CreateGeometryData(GeometryBufferPool *pool,const GeometryVertexFormat &gvf,const uint32_t vc,
                                 const uint64_t retire_epoch)
{
    if(!pool)return(nullptr);
    if(vc<=0)return(nullptr);
    if(gvf.GetCount()==0)return(nullptr);

    GeometryDataPool *data=new GeometryDataPool(pool,gvf,vc,retire_epoch);

    // L3-3a：子范围取得失败时对象不可用 —— 直接丢弃，绝不发布一个
    // 「看起来有效但没有区间」的几何数据（GetVertexOffset/CreateVertexAttribBuffer 都会踩空节点）。
    if(!data->HasSubranges())
    {
        MLogErrorF(SceneGeo,"[GeometryDataPool] 子范围申请失败，拒绝发布几何数据（vc={}）",vc);
        GeometryDataLifecycleAccess::Destroy(data);
        return(nullptr);
    }

    return(data);
}
}//namespace hgl::scene
