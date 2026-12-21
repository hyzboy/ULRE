#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/scene/tile/TileData.h>
#include<hgl/scene/module/TextureManager.h>



namespace
{
    using namespace hgl;

    void AnalyseSize(uint &fw,uint &fh,const uint w,const uint h,const uint count,const uint32_t max_texture_size)
    {
        const uint mw=max_texture_size/w;
        const uint mh=max_texture_size/h;

        if(mw*mh<=count)        //最大值都不够，那就算了
        {
            fw=max_texture_size;
            fh=max_texture_size;

            return;
        }

        fw=fh=1;

        while(count>(fw/w)*(fh/h))
        {
            if(fw>=max_texture_size)
            {
                fw=max_texture_size;
            }

            if(fh>=max_texture_size)
            {
                fh=max_texture_size;
            }

            if(fw>fh)
            {
                fh<<=1;
            }
            else
            {
                fw<<=1;
            }
        }
    }//void AnalyseSize
}//namespace

namespace hgl::scene{
TileData *TextureManager::CreateTileData(const VkFormat format,const uint width,const uint height,const uint count)
{
    if(!::hgl::render::vulkan::CheckVulkanFormat(format))
        return(nullptr);

    if(width<=0||height<=0||count<=0)
        return(nullptr);

    const uint32_t max_2d_texture=GetPhyDevice()->GetMaxImage2D();

    uint tex_width,tex_height;

    AnalyseSize(tex_width,tex_height,width,height,count,max_2d_texture);

    const ::hgl::render::vulkan::Format *vf=::hgl::render::vulkan::GetVulkanFormat(format);

    if(!vf)return(nullptr);

    ::hgl::render::vulkan::Texture2D *tex=nullptr;
    VkExtent2D extent={tex_width,tex_height};

    if(RangeCheck(vf->color))
    {
        U8String name=U8String((const u8char *)u8"TileColor_")+U8String::numberOf(width)+U8_TEXT("x")+U8String::numberOf(height);

        tex=CreateTexture2D(new ::hgl::render::vulkan::ColorTextureCreateInfo(format,extent,name));
    }
    else
    if(RangeCheck(vf->depth))
    {
        U8String name=U8String((const u8char *)u8"TileDepth_")+U8String::numberOf(width)+U8_TEXT("x")+U8String::numberOf(height);

        tex=CreateTexture2D(new ::hgl::render::vulkan::DepthTextureCreateInfo(format,extent,name));
    }
    else
        return(nullptr);

    return(new TileData(this,tex,width,height));
}
}//namespace hgl::scene
