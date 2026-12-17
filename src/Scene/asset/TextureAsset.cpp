#include<hgl/scene/asset/TextureAsset.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/utf.h>



namespace hgl::scene
{
    TextureAsset::TextureAsset(TextureManager *tm)
        :tex_manager(tm)
    {
        // 句柄由 TextureManager 的句柄表拥有（裸指针 + 显式 delete），不走引用计数销毁路径。
        // 保留 MetaObject 默认的 KeepMetaUnloadPayload：即便有人误用 RefPtr，归零也只会卸载
        // 负载，不会把表里的指针变成悬垂。
        SetRefZeroPolicy(RefZeroPolicy::KeepMetaUnloadPayload);
    }

    bool TextureAsset::OnInitMeta()
    {
        return(true);
    }

    void TextureAsset::OnReleaseMeta()
    {
        texture         = nullptr;
        content_ready   =false;
        async_requested =false;
        async_request_id=0;
        array_uri       =OSString();
    }

    bool TextureAsset::OnLoadPayload()
    {
        if(texture)
            return(true);

        if(source_kind!=TextureURIKind::File
         &&source_kind!=TextureURIKind::CubeFile
         &&source_kind!=TextureURIKind::OctaFile)
        {
            // RenderTarget / TextureArray 来源没有「单张文件」可读：
            // RT 等 RenderTargetManager 绑定，数组在创建时就装配完了。
            MLogError(SceneAsset, OS_TEXT("[TextureAsset] 非文件来源的句柄不支持同步加载（kind=%u, %s）"),
                      static_cast<uint>(source_kind),
                      GetMeta().source_path.c_str());
            return(false);
        }

        if(!tex_manager)
        {
            MLogError(SceneAsset, OS_TEXT("[TextureAsset] 同步加载失败：未绑定 TextureManager（%s）"),
                      GetMeta().source_path.c_str());
            return(false);
        }

        texture=(source_kind==TextureURIKind::CubeFile)
              ? (vk::Texture *)tex_manager->LoadTextureCube(meta.source_path,auto_mipmaps)
              : (vk::Texture *)tex_manager->LoadTexture2D(meta.source_path,auto_mipmaps);

        if(!texture)
        {
            MLogError(SceneAsset, OS_TEXT("[TextureAsset] 纹理加载失败：%s"),meta.source_path.c_str());
            return(false);
        }

        // 同步路径同样要置「内容就绪」：否则 `IsReady()` 恒为 false（它要求
        // `texture && content_ready`），句柄会被渲染门禁永久判为未就绪。
        content_ready=true;

        return(true);
    }

    void TextureAsset::OnUnloadPayload()
    {
        // 纹理对象归 TextureManager 的 texture_set 所有（本引擎目前不销毁纹理），
        // 句柄只放弃观察权，不做 Release —— 否则会同时抹掉按文件名索引的缓存。
        texture         = nullptr;
        async_requested = false;
        async_request_id= 0;
    }

    bool TextureAsset::SetupFromFilename(const OSString &filename,bool auto_mipmaps)
    {
        if(filename.IsEmpty())
        {
            MLogError(SceneAsset, u8"[TextureAsset] SetupFromFilename 收到空文件名");
            return(false);
        }

        if(!tex_manager)
        {
            MLogError(SceneAsset, OS_TEXT("[TextureAsset] SetupFromFilename 时未绑定 TextureManager（%s）"),
                      filename.c_str());
            return(false);
        }

        // 作者可以直接写 `rt:GBuffer:depth`，因此这里统一走 URI 解析。
        const TextureURI uri=TextureURI::Parse(filename);

        if(!uri.IsValid())
        {
            MLogError(SceneAsset, OS_TEXT("[TextureAsset] 纹理 URI 非法：%s"),filename.c_str());
            return(false);
        }

        if(uri.IsRenderTarget())
            return SetupFromRenderTarget(uri.path,uri.attachment);

        if(uri.IsCubeFile())
        {
            // 立方体贴图与 2D 走不同的加载器（`LoadTextureCube`），因此在这里就定住来源类型。
            source_kind         =TextureURIKind::CubeFile;
            meta.source_path    =uri.path;
            meta.asset_type     =OS_TEXT("TextureCube");
            this->auto_mipmaps  =auto_mipmaps;

            if(!Init())
                return(false);

            if(!tex_manager->GetDevice())
                return(true);

            // 异步链路（`TextureStreamingSystem`）只服务 2D，没有 cube 的上传任务类型；
            // 而天空盒这类贴图数量极少、一次性用到底，所以在这里同步装完，
            // 句柄立刻进入 Resident ⇒ 流式系统看到 `IsReady()` 会直接跳过，不会误当 2D 读。
            return(LoadPayload());
        }

        // 八面体投影：存储仍是 2D 纹理（`LoadTexture2D` + 异步流式链路），
        // 投影语义由 kind 声明；与「`.TexOct` 后缀 + File」的旧写法并行。
        if(uri.IsOctaFile())
        {
            source_kind         =TextureURIKind::OctaFile;
            meta.source_path    =uri.path;
            meta.asset_type     =OS_TEXT("Texture2D");
            this->auto_mipmaps  =auto_mipmaps;

            return(Init());
        }

        source_kind         =TextureURIKind::File;
        meta.source_path    =uri.path;
        meta.asset_type     =OS_TEXT("Texture2D");
        this->auto_mipmaps  =auto_mipmaps;

        return(Init());
    }

    bool TextureAsset::SetupFromRenderTarget(const OSString &target,const OSString &attachment)
    {
        if(target.IsEmpty())
        {
            MLogError(SceneAsset, u8"[TextureAsset] SetupFromRenderTarget 收到空 RenderTarget 名");
            return(false);
        }

        if(!Init())
            return(false);

        source_kind     =TextureURIKind::RenderTarget;
        rt_target       =target;
        rt_attachment   =attachment.IsEmpty()?OSString(kTextureURIAttachmentColor):attachment;

        // source_path 保留目标名，GetFilename()/日志仍然可读，但不会进入文件名去重表。
        meta.source_path=target;
        meta.asset_type =OS_TEXT("RenderTargetTexture");

        return(true);
    }

    bool TextureAsset::SetupFromTexture(vk::Texture *tex)
    {
        if(!tex)
        {
            MLogError(SceneAsset, u8"[TextureAsset] SetupFromTexture 收到空纹理");
            return(false);
        }

        if(!Init())
            return(false);

        texture      =tex;
        content_ready=true;
        payload_state=PayloadState::Resident;

        return(true);
    }

    bool TextureAsset::SetupFromTextureArray(const TextureArraySpec &spec,const OSString &uri_text)
    {
        if(spec.layers.GetCount()<=0||spec.name.IsEmpty())
        {
            MLogError(SceneAsset, u8"[TextureAsset] SetupFromTextureArray 收到空规约");
            return(false);
        }

        if(!tex_manager)
        {
            MLogError(SceneAsset, u8"[TextureAsset] SetupFromTextureArray 时未绑定 TextureManager（%s）",
                      spec.name.c_str());
            return(false);
        }

        if(!Init())
            return(false);

        source_kind=TextureURIKind::TextureArray;
        array_uri  =uri_text;

        meta.source_path=ResolveTextureArraySpecPath(TextureURI::Parse(uri_text));
        meta.asset_type =OS_TEXT("Texture2DArray");

        if(!tex_manager->GetDevice())
        {
            // 无 GPU 设备环境（离线配方校验/资产工具）保留句柄元数据并处于 MetaOnly
            payload_state=PayloadState::MetaOnly;
            return(true);
        }

        // 数组层是一次性上传的：装配完就定死，没有「先给句柄、稍后填内容」的中间态。
        vk::Texture2DArray *array=tex_manager->BuildTextureArray(spec);

        if(!array)
        {
            FailAsyncLoad("数组层装配失败");
            return(false);
        }

        return(CommitAsyncTexture(array));
    }

    void TextureAsset::MarkAsyncRequested(const uint64 request_id)
    {
        async_requested =true;
        async_request_id=request_id;

        if(payload_state==PayloadState::MetaOnly
         ||payload_state==PayloadState::LoadFailed)
            payload_state=PayloadState::Loading;
    }

    void TextureAsset::ClearAsyncRequest()
    {
        async_requested =false;
        async_request_id=0;

        if(payload_state==PayloadState::Loading || payload_state==PayloadState::LoadFailed)
            payload_state=PayloadState::MetaOnly;
    }

    bool TextureAsset::CommitAsyncTexture(vk::Texture *tex)
    {
        if(!tex)
        {
            FailAsyncLoad("CommitAsyncTexture 收到空纹理");
            return(false);
        }

        texture         =tex;
        content_ready   =true;
        async_requested =false;
        async_request_id=0;
        payload_state   =PayloadState::Resident;

        return(true);
    }

    void TextureAsset::FailAsyncLoad(const char *reason)
    {
        // source_path 是 OSString（Windows 上是 UTF-16），而 reason 是 UTF-8 —— 统一转成
        // UTF-8 再用 %s，否则格式化参数与格式串编码不一致，日志会输出乱码甚至读越界。
        const U8String u8_path=ToU8String(meta.source_path);

        MLogError(SceneAsset, u8"[TextureAsset] 异步加载失败：%s（%s）",
                  reinterpret_cast<const char *>(u8_path.c_str()),
                  reason?reason:"未指明原因");

        texture         =nullptr;
        content_ready   =false;
        async_requested =false;
        async_request_id=0;
        payload_state   =PayloadState::LoadFailed;
    }

    bool TextureAsset::BindRenderTargetTexture(vk::Texture *tex)
    {
        if(source_kind!=TextureURIKind::RenderTarget)
        {
            MLogError(SceneAsset, OS_TEXT("[TextureAsset] BindRenderTargetTexture 用在非 RT 句柄上（%s）"),
                      meta.source_path.c_str());
            return(false);
        }

        if(!tex)
        {
            MLogError(SceneAsset, OS_TEXT("[TextureAsset] BindRenderTargetTexture 收到空纹理（rt:%s:%s）"),
                      rt_target.c_str(),
                      rt_attachment.c_str());
            payload_state=PayloadState::LoadFailed;
            return(false);
        }

        texture         =tex;
        content_ready   =false;     ///<容器就绪≠内容就绪：等生产方画过一次
        async_requested =false;
        async_request_id=0;
        payload_state   =PayloadState::Resident;

        return(true);
    }

    void TextureAsset::MarkContentReady()
    {
        if(!texture||content_ready)
            return;

        content_ready=true;

        MLogDebug(SceneAsset, OS_TEXT("[TextureAsset] RT 内容就绪（rt:%s:%s）"),
                  rt_target.c_str(),
                  rt_attachment.c_str());
    }

    void TextureAsset::UnbindRenderTargetTexture(const char *reason)
    {
        if(source_kind!=TextureURIKind::RenderTarget)
            return;

        if(texture)
            MLogInfo(SceneAsset, OS_TEXT("[TextureAsset] RT 附件解绑（rt:%s:%s，%s）"),
                     rt_target.c_str(),
                     rt_attachment.c_str(),
                     reason?reason:"未指明原因");

        // 句柄本身必须活着：它可能已经被材质收下，重建后会自动重新绑定。
        texture         =nullptr;
        content_ready   =false;
        async_requested =false;
        async_request_id=0;
        payload_state   =PayloadState::MetaOnly;
    }

    U8String TextureAsset::GetResourceId()const
    {
        switch(source_kind)
        {
            case TextureURIKind::File:
            {
                if(!meta.source_path.IsEmpty())
                {
                    U8String id(auto_mipmaps ? u8"texfile-mipmap:" : u8"texfile:");

                    id+=ToU8String(meta.source_path);
                    return id;
                }

                break;
            }
            case TextureURIKind::CubeFile:
            {
                if(!meta.source_path.IsEmpty())
                {
                    U8String id(auto_mipmaps ? u8"texcubefile-mipmap:" : u8"texcubefile:");

                    id+=ToU8String(meta.source_path);
                    return id;
                }

                break;
            }
            case TextureURIKind::OctaFile:
            {
                if(!meta.source_path.IsEmpty())
                {
                    // 与 File 同路径但不同身份：投影语义不同，绑定槽位不可互换。
                    U8String id(auto_mipmaps ? u8"texoctfile-mipmap:" : u8"texoctfile:");

                    id+=ToU8String(meta.source_path);
                    return id;
                }

                break;
            }
            case TextureURIKind::RenderTarget:
            {
                if(!rt_target.IsEmpty())
                {
                    U8String id(u8"rtex:");

                    id+=ToU8String(rt_target);
                    id+=U8String(u8":");
                    id+=ToU8String(rt_attachment);
                    return id;
                }

                break;
            }
            case TextureURIKind::TextureArray:
            {
                if(!array_uri.IsEmpty())
                {
                    // 直接复用规范化 URI（`texarray:@name` / `texarray:file:path`）：
                    // 同一份规约换写法（@name 与 file: 指向同一文件）会得到两个身份，
                    // 这是有意的 —— 那是两条不同的引用，不假装等价。
                    return ToU8String(array_uri);
                }

                break;
            }
            default:
                break;
        }

        // 没有来源可作身份（典型：`WrapTextureAsset` 只包装一张已在显存里的纹理）
        // ⇒ 退回纹理 ID。这条值与句柄化之前 `BuildTextureResourceId(Texture*)` 完全一致，
        // 因此把它收敛到资产层不改变任何既有行为，只是让配方侧也能绑定这类句柄。
        if(!texture)
            return U8String();

        U8String id(u8"texid:");

        id+=U8String::numberOf(texture->GetID());
        return id;
    }
}//namespace hgl::scene
