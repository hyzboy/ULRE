#include<hgl/scene/mesh/ModelStreaming.h>
#include<hgl/scene/mesh/LoadStaticMesh.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include<cstring>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::scene
{
    ModelStreamingRequest::~ModelStreamingRequest()
    {
        Cancel();
    }

    void ModelStreamingRequest::ReleaseBytes()
    {
        if(pack_bytes)
        {
            hgl_free(pack_bytes);
            pack_bytes=nullptr;
        }

        pack_size=0;
    }

    void ModelStreamingRequest::Cancel()
    {
        ReleaseBytes();

        if(state!=ModelStreamingState::Built)
            state=ModelStreamingState::Idle;
    }

    bool ModelStreamingRequest::SetPackBytes(const void *data,uint32 size,const OSString &path)
    {
        if(!data||size==0)
        {
            MLogErrorF(SceneMesh,"[ModelStreaming] SetPackBytes 收到空字节");
            return(false);
        }

        Cancel();

        pack_bytes=hgl_malloc(static_cast<size_t>(size));

        if(!pack_bytes)
        {
            MLogErrorF(SceneMesh,"[ModelStreaming] 模型包缓冲分配失败（{} 字节）",size);
            state=ModelStreamingState::Failed;
            return(false);
        }

        memcpy(pack_bytes,data,static_cast<size_t>(size));
        pack_size=size;
        pack_path=path;
        state=ModelStreamingState::Ready;
        return(true);
    }

    bool ModelStreamingRequest::Build(::hgl::render::vulkan::Device *device,
                                      GeometryAssetRegistry *geo_registry,
                                      const GeometryVertexFormat &geometry_vertex_format,
                                      const ::hgl::mtl::MaterialRecipe *recipe,
                                      const OSString &base_dir,
                                      std::vector<PrimitiveAsset> &out_assets,
                                      std::vector<StaticMeshNode> &out_nodes,
                                      std::vector<int32_t>        &out_root_nodes,
                                      const ::hgl::mtl::MaterialRecipe *const *material_recipes,
                                      const uint32_t material_recipe_count,
                                      ModelMeta *out_meta)
    {
        if(state!=ModelStreamingState::Ready||!pack_bytes||pack_size==0)
        {
            MLogErrorF(SceneMesh,"[ModelStreaming] Build 时机不对（当前状态 {}）",
                      static_cast<int>(state));
            return(false);
        }

        const bool ok=LoadModelFromMemory(device,
                                          geo_registry,
                                          geometry_vertex_format,
                                          recipe,
                                          pack_bytes,
                                          pack_size,
                                          pack_path,
                                          base_dir,
                                          out_assets,
                                          out_nodes,
                                          out_root_nodes,
                                          material_recipes,
                                          material_recipe_count,
                                          out_meta);

        ReleaseBytes();
        state=ok?ModelStreamingState::Built:ModelStreamingState::Failed;
        return(ok);
    }
}//namespace hgl::scene
