#ifndef HGL_GRAPH_VULKAN_TEXTURE_INCLUDE
#define HGL_GRAPH_VULKAN_TEXTURE_INCLUDE

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/render/vulkan/VKImageView.h>
#include<hgl/type/String.h>
#include<hgl/render/vulkan/VKTextureCreateInfo.h>
#include<hgl/sync/Atomic.h>
#include<hgl/render/vulkan/VKTextureOwner.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{

using TextureID=int;
class Texture
{
protected:

    TextureOwner *owner;
    TextureID texture_id;
    uint64_t unique_id_=0;
    uint64_t content_revision_=0;

    TextureData *data;

    /**
     * 本纹理**图像分配**在纹理槽表里的句柄（`TextureObjectTag` 域）。
     *
     * 未登记保持无效句柄：此时它没有权威身份，用途账本必须 fail-closed 拒绝，
     * 而不是退回某个计数器冒充身份。登记由 `TextureManager` 在创建时一次性绑定。
     */
    TextureObjectHandle handle_;

public:

    TextureOwner *              GetOwner            ()      {return owner;}
    const TextureID             GetID               ()const noexcept {return texture_id;}
    uint64_t                    GetUniqueID         ()const noexcept {return unique_id_;}
    uint64_t                    GetContentRevision  ()const noexcept {return content_revision_;}

    /**
     * 绑定本纹理的图像分配句柄。**一次性**：同值重复调用幂等返回 true，
     * 换值重绑直接拒绝 —— 允许换绑会让旧句柄的所有持有者静默指向另一块图像。
     * 无效句柄一律拒绝，避免把「未登记」写进对象。
     */
    bool                        BindHandle(const TextureObjectHandle &handle) noexcept
    {
        if(!handle.IsValid())
            return false;

        if(handle_.IsValid())
            return handle_==handle;

        handle_=handle;
        return true;
    }

    /// 未登记 ⇒ 无效句柄（调用方必须 fail-closed，不得退回 `unique_id_`）。
    TextureObjectHandle         GetHandle           ()const noexcept {return handle_;}
    bool                        HasHandle           ()const noexcept {return handle_.IsValid();}

    TextureData *               GetData             ()      {return data;}

    /// 仅供 TextureManager 的候选发布事务原子交换图像数据（旧数据随另一对象延迟退休）。
    void SwapDataWith(Texture &other) noexcept
    {
        TextureData *tmp=data;
        data=other.data;
        other.data=tmp;
    }

    /**
     * 交出图像数据而**不**销毁其 GPU 资源（登记失败回滚用）。
     *
     * 创建失败时资源所有权仍归调用方（与其既有失败约定一致：`Clear(tci)` 负责
     * 释放）。交出后本对象析构不再触碰 image/memory/view，调用方拿到的是原本会
     * 由纹理销毁的结构体指针，需要自行 `delete`（`TextureData` 无析构语义）。
     */
    TextureData *               DetachData          ()      {TextureData *d=data;data=nullptr;return d;}

    VkDeviceMemory              GetDeviceMemory     ()      {return data?(data->memory?data->memory->operator VkDeviceMemory():VK_NULL_HANDLE):VK_NULL_HANDLE;}
    VkImage                     GetImage            ()      {return data?data->image:VK_NULL_HANDLE;}
    bool                        OwnsImage           ()const noexcept {return data?data->owns_image:false;}
    VkImageLayout               GetImageLayout      ()      {return data?data->image_layout:VK_IMAGE_LAYOUT_UNDEFINED;}
    void                        SetImageLayout      (VkImageLayout layout) {if(data) data->image_layout = layout;}
    VkImageView                 GetVulkanImageView  ()      {return data?data->image_view->GetImageView():VK_NULL_HANDLE;}

    DeviceMemory *              GetMemory           ()      {return data?data->memory:nullptr;}
    ImageView *                 GetImageView        ()      {return data?data->image_view:nullptr;}

    const uint32                GetMipLevel         ()const {return data?data->miplevel:0;}
    const uint32                GetLayerCount       ()const {return data?data->image_layers:0;}
    VkImageLayout GetSubresourceLayout(uint32 mip,uint32 layer)const
    {
        if(!data||!data->subresource_layouts.GetCount())return data?data->image_layout:VK_IMAGE_LAYOUT_UNDEFINED;
        if(mip>=data->miplevel||layer>=data->image_layers)return VK_IMAGE_LAYOUT_UNDEFINED;
        return data->subresource_layouts.GetData()[(int)(mip*data->image_layers+layer)];
    }
    void SetSubresourceLayout(uint32 mip,uint32 layer,VkImageLayout layout)
    {
        if(!data||mip>=data->miplevel||layer>=data->image_layers)return;
        const int expected=(int)(data->miplevel*data->image_layers);
        if(data->subresource_layouts.GetCount()<expected)
        {
            data->subresource_layouts.Resize(expected);
            for(int i=0;i<expected;++i) data->subresource_layouts[i]=data->image_layout;
        }
        data->subresource_layouts[(int)(mip*data->image_layers+layer)]=layout;
    }
    const uint32 GetPublishedMipBase()const{return data?data->published_base_mip:0;}
    const uint32 GetPublishedMipCount()const{return data?data->published_mip_count:0;}
    void PublishMipRange(uint32 base,uint32 count)
    {
        if(!data||!count||base>=data->miplevel)return;
        if(base+count>data->miplevel)count=data->miplevel-base;
        data->published_base_mip=base;
        data->published_mip_count=count;
    }
    const bool                  IsOptimal           ()const {return data?data->tiling==VK_IMAGE_TILING_OPTIMAL:false;}
    const bool                  IsLinear            ()const {return data?data->tiling==VK_IMAGE_TILING_LINEAR:false;}

    const VkFormat              GetFormat           ()const {return data?data->image_view->GetFormat():VK_FORMAT_UNDEFINED;}
    const VkImageAspectFlags    GetAspect           ()const {return data?data->image_view->GetAspectFlags():0;}
    ImageUsageFlags             GetUsage            ()const {return data?data->usage:ImageUsageFlags{};}
    const VkExtent3D *          GetExtent           ()const {return data?&data->image_view->GetExtent():nullptr;}

    /**
     * 返回 bindless 采样用 image view。
     * 默认即主 view；2D 纹理覆写为单层 2D_ARRAY companion view。
     */
    virtual VkImageView         GetBindlessArrayView ()       {return GetVulkanImageView();}

    /**
     * 返回 bindless Cubemap 采样用 image view（textureCubeArray[]）。
     * 仅 TextureCube 覆写返回 CUBE_ARRAY companion view；其余纹理返回空句柄，
     * BindlessTextureManager 据此分流到不同 binding。
     */
    virtual VkImageView         GetBindlessCubeView  ()       {return VK_NULL_HANDLE;}

protected:

    /**
     * @brief 构造/析构**只对 `TextureManager` 开放**。
     *
     * 业务层不得 `new Texture2D` / `delete Texture*`：创建统一走
     * `TextureManager::CreateTexture2D/CreateTextureCube/CreateTexture2DArray`
     * （或资产句柄的加载路径），销毁统一由 `TextureManager` 在份额与凭据
     * 退休证据成立后执行。纹理对象的析构会把 VkImage/ImageView 交给设备，
     * 在这里放开一句 `delete` 就等于把设备状态赌在析构顺序上。
     */
    friend class ::hgl::scene::TextureManager;

    /// Marks a completed, synchronous content publication. Never advance this
    /// when a copy was merely recorded or failed.
    void MarkContentChanged() noexcept
    {
        ++content_revision_;
        if(content_revision_==0)
            ++content_revision_;
    }

    Texture(TextureOwner *tm,const TextureID &id,TextureData *td)
    {
        owner=tm;
        texture_id=id;
        data=td;
        static hgl::atom_uint64 next_uid{1};
        unique_id_=next_uid.fetch_add(1,std::memory_order_relaxed);

        // c21-images：主视图在这里登记（唯一入口）。伴生视图是惰性创建的，
        // 由各自的 `GetBindlessArrayView` 在创建后登记。
        if(data && data->image_view && owner)
            data->main_view_handle = owner->RegisterImageView(data->image_view);
    }

public:

    /// 主（附件）视图身份；未登记/无所有者时为无效句柄。
    ImageViewHandle GetMainViewHandle() const { return data ? data->main_view_handle : ImageViewHandle(); }

    /// bindless 伴生视图身份；尚未创建时为无效句柄。
    ImageViewHandle GetArrayViewHandle() const { return data ? data->array_view_handle : ImageViewHandle(); }

protected:

    virtual ~Texture();
};//class Texture

//class Texture1D:public Texture
//{
//    uint32_t length;
//};//class Texture1D:public Texture

//class Texture1DArray:public Texture
//{
//    uint32_t length,count;
//};//class Texture1DArray:public Texture

class Texture2D:public Texture
{
protected:

    friend class ::hgl::scene::TextureManager;

    using Texture::Texture;
    virtual ~Texture2D()=default;

public:

    static VkImageViewType GetImageViewType(){return VK_IMAGE_VIEW_TYPE_2D;}

    const uint32_t GetWidth ()const{return data?data->image_view->GetExtent().width:0;}
    const uint32_t GetHeight()const{return data?data->image_view->GetExtent().height:0;}

    /**
     * 惰性创建单层 2D_ARRAY companion view，供 bindless sampler2DArray[] 采样。
     * 主 view 保持 2D 类型，不影响 RTV/DSV。
     */
    VkImageView GetBindlessArrayView() override;
};//class Texture2D:public Texture

class Texture2DArray:public Texture
{
protected:

    friend class ::hgl::scene::TextureManager;

    using Texture::Texture;
    virtual ~Texture2DArray()=default;

public:

    static VkImageViewType GetImageViewType(){return VK_IMAGE_VIEW_TYPE_2D_ARRAY;}

    const uint32_t GetWidth ()const{return data?data->image_view->GetExtent().width:0;}
    const uint32_t GetHeight()const{return data?data->image_view->GetExtent().height:0;}
    const uint32_t GetLayer ()const{return data?data->image_view->GetExtent().depth:0;}

    /// 仅包含全部层共同完成 Mip 范围的采样视图；物理完整链主视图不得从该入口公开给流式采样。
    VkImageView GetBindlessArrayView() override;
};//class Texture2DArray:public Texture

//class Texture3D:public Texture
//{
//    uint32_t width,height,depth;
//};//class Texture3D:public Texture

class TextureCube:public Texture
{
protected:

    friend class ::hgl::scene::TextureManager;

    using Texture::Texture;
    ~TextureCube()=default;

public:

    static VkImageViewType GetImageViewType(){return VK_IMAGE_VIEW_TYPE_CUBE;}

    const uint32_t GetWidth ()const{return data?data->image_view->GetExtent().width:0;}
    const uint32_t GetHeight()const{return data?data->image_view->GetExtent().height:0;}

    /**
     * 惰性创建 6 层 CUBE_ARRAY companion view（单张 Cubemap = DEPTH 1 的
     * CubeArray），供 bindless textureCubeArray[] 采样——
     * 与 Texture2D 的 2D_ARRAY companion view 模式完全一致。
     */
    VkImageView GetBindlessArrayView() override;

    /// Cube 纹理：bindless 写入走 binding=2(textureCubeArray)
    VkImageView GetBindlessCubeView() override {return GetBindlessArrayView();}
};//class TextureCube:public Texture

//class TextureCubeArray:public Texture
//{
//    uint32_t width,height,count;
//};//class TextureCubeArray:public Texture

}//namespace hgl::render::vulkan
#endif//HGL_GRAPH_VULKAN_TEXTURE_INCLUDE
