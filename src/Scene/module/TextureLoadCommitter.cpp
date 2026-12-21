#include<hgl/scene/module/TextureLoadCommitter.h>
#include<hgl/scene/texture/TextureMemoryLoader.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/utf.h>



namespace hgl::scene
{
    uint64 TextureLoadCommitter::CommitTexture2D(const LoadedFile *file,
                                                bool auto_mipmaps,
                                                UploadPriority priority,
                                                uint32 bindless_handle,
                                                void (*callback)(GpuUploadTask *,void *),
                                                void *user_data)
    {
        if(!tex_manager||!file)
            return(0);

        const uint8 *data=file->GetData();
        const uint64 size=file->GetSize();

        if(!data||size==0)
        {
            MLogErrorF(SceneModule,"[TextureLoadCommitter] empty payload: {}",to_u8(file->GetFilename().c_str(),file->GetFilename().Length()).c_str());
            return(0);
        }

        // VkTextureLoader 已在 Load 内把像素同步拷进 staging 缓冲，这里返回后字节即可释放
        const uint64 task_id=CreateTexture2DFromMemoryAsync(tex_manager,
                                                            data,
                                                            (int64)size,
                                                            auto_mipmaps,
                                                            priority,
                                                            bindless_handle,
                                                            callback,
                                                            user_data,
                                                            file->GetFilename());

        if(task_id==0)
            MLogErrorF(SceneModule,"[TextureLoadCommitter] submit failed: {}",to_u8(file->GetFilename().c_str(),file->GetFilename().Length()).c_str());

        return(task_id);
    }

    bool TextureLoadCommitter::CommitTexture2DArrayLayer(const LoadedFile *file,
                                                         ::hgl::render::vulkan::Texture2DArray *array,
                                                         uint32 layer)
    {
        if(!tex_manager||!file||!array)
            return(false);

        const uint8 *data=file->GetData();
        const uint64 size=file->GetSize();

        if(!data||size==0)
        {
            MLogErrorF(SceneModule,"[TextureLoadCommitter] empty payload for array layer {}: {}",
                      layer,to_u8(file->GetFilename().c_str(),file->GetFilename().Length()).c_str());
            return(false);
        }

        return(LoadTexture2DLayerFromMemory(tex_manager,array,layer,data,(int64)size,file->GetFilename()));
    }

    uint64 TextureLoadCommitter::CommitTexture2DDirect(const LoadedFile *file,
                                                       ::hgl::render::vulkan::Buffer *staging,
                                                       bool auto_mipmaps,
                                                       UploadPriority priority,
                                                       uint32 bindless_handle,
                                                       void (*callback)(GpuUploadTask *,void *),
                                                       void *user_data)
    {
        if(!tex_manager||!file)
        {
            if(staging)
                staging->Unmap();       // 口径统一:返回 0 前映射必定已关闭，调用方只管 delete
            return(0);
        }

        if(!staging)
            return(0);

        if(!file->IsDirectBuffer())
        {
            MLogErrorF(SceneModule,"[TextureLoadCommitter] not a direct-buffer payload: {}",
                      to_u8(file->GetFilename().c_str(),file->GetFilename().Length()).c_str());
            staging->Unmap();
            return(0);
        }

        const void *data=file->GetData();
        const uint64 size=file->GetSize();

        if(!data||size==0)
        {
            MLogErrorF(SceneModule,"[TextureLoadCommitter] empty direct payload: {}",
                      to_u8(file->GetFilename().c_str(),file->GetFilename().Length()).c_str());
            staging->Unmap();
            return(0);
        }

        // 零拷贝:字节就在 staging 里，这里只解析头部并转交上传任务(内部完成 Unmap)
        const uint64 task_id=CreateTexture2DFromStagingAsync(tex_manager,
                                                             data,
                                                             (int64)size,
                                                             staging,
                                                             auto_mipmaps,
                                                             priority,
                                                             bindless_handle,
                                                             callback,
                                                             user_data,
                                                             file->GetFilename());

        if(task_id==0)
            MLogErrorF(SceneModule,"[TextureLoadCommitter] direct submit failed: {}",
                      to_u8(file->GetFilename().c_str(),file->GetFilename().Length()).c_str());

        return(task_id);
    }

    uint64 TextureLoadCommitter::CommitTextureCube(const LoadedFile *file,
                                                   bool auto_mipmaps,
                                                   UploadPriority priority,
                                                   uint32 bindless_handle,
                                                   void (*callback)(GpuUploadTask *,void *),
                                                   void *user_data)
    {
        if(!tex_manager||!file)
            return(0);

        const uint8 *data=file->GetData();
        const uint64 size=file->GetSize();
        if(!data||size==0)
        {
            MLogErrorF(SceneModule,"[TextureLoadCommitter] empty cube payload");
            return(0);
        }

        return CreateTextureCubeFromMemoryAsync(tex_manager,data,static_cast<int64>(size),
                                                auto_mipmaps,priority,bindless_handle,
                                                callback,user_data,file->GetFilename());
    }

    uint64 TextureLoadCommitter::CommitTextureCubeDirect(const LoadedFile *file,
                                                         ::hgl::render::vulkan::Buffer *staging,
                                                         bool auto_mipmaps,
                                                         UploadPriority priority,
                                                         uint32 bindless_handle,
                                                         void (*callback)(GpuUploadTask *,void *),
                                                         void *user_data)
    {
        if(!tex_manager||!file||!staging)
        {
            if(staging)
                staging->Unmap();
            return(0);
        }

        if(!file->IsDirectBuffer())
        {
            staging->Unmap();
            MLogErrorF(SceneModule,"[TextureLoadCommitter] cube payload is not a direct buffer");
            return(0);
        }

        const void *data=file->GetData();
        const uint64 size=file->GetSize();
        if(!data||size==0)
        {
            staging->Unmap();
            return(0);
        }

        return CreateTextureCubeFromStagingAsync(tex_manager,data,static_cast<int64>(size),staging,
                                                 auto_mipmaps,priority,bindless_handle,
                                                 callback,user_data,file->GetFilename());
    }
}//namespace hgl::scene