#include"VKTextureLoader.h"
#include<hgl/io/FileInputStream.h>

namespace hgl::scene{
template<> void VkTextureLoader<vk::TextureCube,TextureCubeLoader>::OnExtent(VkExtent3D &extent)
{
    extent.width    =file_header.width;
    extent.height   =file_header.height;
    extent.depth    =1;
}

template<> vk::TextureCube *VkTextureLoader<vk::TextureCube,TextureCubeLoader>::OnCreateTexture(vk::TextureCreateInfo *tci)
{
    return tex_manager->CreateTextureCube(tci);
}

vk::TextureCube *CreateTextureCubeFromFile(TextureManager *tm,const OSString &filename,bool auto_mipmaps)
{
    if(!tm||!tm->GetDevice()||filename.IsEmpty())
        return(nullptr);

    VkTextureLoader<vk::TextureCube,TextureCubeLoader> loader(tm,auto_mipmaps,filename);

    if(!loader.Load(filename))
        return(nullptr);

    return loader.CreateTexture(loader.GetFileHeader(),loader.GetTextureFormat(),loader.GetZeroMipmapBytes());
}
}//namespace hgl::scene
