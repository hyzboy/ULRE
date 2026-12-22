#include<hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/vulkan/assets/GeometryAssetFile.h>
#include<hgl/scene/vulkan/assets/GeometryAssetSpec.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/utf.h>



namespace hgl::scene
{
    GeometryAsset::GeometryAsset(GeometryAssetRegistry *reg,::hgl::render::vulkan::Device *dev,BufferManager *bm)
        :registry(reg)
        ,device(dev)
        ,buffer_manager(bm)
    {
        // 句柄由注册器的表拥有（裸指针 + 显式 delete），不走引用计数销毁路径。
        // 保留 KeepMetaUnloadPayload：即便有人误用 RefPtr，归零也只会卸载负载。
        SetRefZeroPolicy(RefZeroPolicy::KeepMetaUnloadPayload);
    }

    GeometryAsset::~GeometryAsset()
    {
        // 直接 delete 绕过 payload 状态机时也要把几何体带走，否则必然泄漏。
        // 但退休未开放时，析构 delete 等于用析构赌设备状态（R4-pre-a）：保活 + 记账，
        // 由关闭报告计入残留（O1 = leak_and_report），与 OnUnloadPayload 同一口径。
        if(geometry && registry && !registry->IsGPURetireOpen())
        {
            // 只记账会让指针随析构一起丢失：交给注册表保活，关闭静默点统一回收。
            registry->RetainRefusedGeometry(geometry,"GeometryAsset::~GeometryAsset");
            geometry=nullptr;
            return;
        }

        if(geometry)
        {
            GeometryFactoryInternal::Destroy(geometry);
            geometry=nullptr;
        }

        Release();
    }

    bool GeometryAsset::OnInitMeta()
    {
        return(true);
    }

    void GeometryAsset::OnReleaseMeta()
    {
        geometry        =nullptr;
        async_requested =false;
        async_request_id=0;
    }

    bool GeometryAsset::OnLoadPayload()
    {
        if(geometry)
            return(true);

        // R2-C：准入已关 ⇒ 不再产生新的 GPU 依赖对象（同步兜底路径同样受闸）。
        if(registry && !registry->AdmissionsAllowed("GeometryAsset::OnLoadPayload"))
            return(false);

        // 内置几何体：纯内存计算，没有可等待的 IO，直接建。
        if(spec.kind==GeometryAssetKind::Builtin)
        {
            // 共享顶点池优先：布局由创建器决定，写进它自己那套 GeometryBufferPool/缓冲。
            GeometryCreater *creater=registry?registry->GetSharedCreater():nullptr;

            Geometry *geo=creater
                ?CreateGeometryFromSpec(creater,spec)
                :CreateGeometryFromSpec(device,
                                        buffer_manager,
                                        spec,
                                        &vertex_format);

            if(!geo)
            {
                MLogErrorF(SceneAsset,"[GeometryAsset] 内置几何体创建失败（{}）",
                          reinterpret_cast<const char *>(GetResourceId().c_str()));
                payload_state=PayloadState::LoadFailed;
                return(false);
            }

            return PublishGeometry(geo);
        }

        // 外部文件：同步兜底只给工具/测试用，正常路径是流送系统读盘后提交字节。
        Geometry *geo=CreateGeometryFromSpec(device,
                                             buffer_manager,
                                             spec,
                                             &vertex_format);

        if(!geo)
        {
            MLogErrorF(SceneAsset,"[GeometryAsset] 几何文件加载失败（{}）",
                      reinterpret_cast<const char *>(GetResourceId().c_str()));
            payload_state=PayloadState::LoadFailed;
            return(false);
        }

        return PublishGeometry(geo);
    }

    void GeometryAsset::OnUnloadPayload()
    {
        // A retired shell must not enqueue itself again while completing Release().
        if(!geometry)
        {
            async_requested=false;
            async_request_id=0;
            return;
        }

        // R4-b：负载卸载不再是「就地 delete Geometry」，而是把几何体连同它持有的全局池资源
        // 一起移交注册器的退休记录。理由：归还的前提是「GPU 不再引用」，而 delete 把十一段
        // 归还一次性做完，失败时既无法表达「基行已清但段未还」，也无从重试 ——
        // 交给记录后才能被 R4-c 的分步泵按证据推进。
        // 闸门未开时 BeginRetire 自行记账并返回 false，payload 原样保留（O1 = leak_and_report）。
        if(registry)
        {
            if(!registry->BeginRetire(this,"GeometryAsset::OnUnloadPayload"))
                return;

            async_requested =false;
            async_request_id=0;
            return;
        }

        // 脱离注册器单独构造的句柄（工具/测试路径）：没有记录可接管，只能自己销毁。
        if(geometry)
        {
            GeometryFactoryInternal::Destroy(geometry);
            geometry=nullptr;
        }

        async_requested =false;
        async_request_id=0;
    }

    Geometry * GeometryAsset::DetachGeometryForRetire()
    {
        Geometry *    detached    = geometry;

        geometry        = nullptr;
        closing         = true;
        async_requested = false;
        async_request_id= 0;

        return(detached);
    }

    bool GeometryAsset::SetupFromSpec(const GeometryAssetSpec &new_spec,
                                     const GeometryVertexFormat *format_override)
    {
        if(!device)
        {
            MLogErrorF(SceneAsset,"[GeometryAsset] SetupFromSpec 时未绑定设备");
            return(false);
        }

        spec = new_spec;

        // 共享顶点池时布局由创建器决定，`format_override` / `NormalFormat()` 都不作数
        // （`CreateGeometryFromSpec(creater,spec)` 会忽略规约里的 `[vertex_format]`）。
        GeometryCreater *creater=registry?registry->GetSharedCreater():nullptr;

        vertex_format = creater
            ? creater->GetVertexFormat()
            : (format_override
                ? *format_override
                : GetStandardGeometryVertexFormat(ToVkFormat(spec.vertex_format.normal)));

        // 共享顶点池接管布局时 `format_override` 不生效 ⇒ 身份也不该带格式后缀，
        // 否则同一布局会被拆成多份几何。
        format_override_hash = creater ? 0 : (
            (format_override && format_override->GetCount()>0)
                ? format_override->GetVertexInputHash()
                : 0);

        if(vertex_format.GetCount()==0)
        {
            MLogErrorF(SceneAsset,"[GeometryAsset] SetupFromSpec 得到空的顶点布局");
            return(false);
        }

        if(spec.kind==GeometryAssetKind::File)
        {
            if(spec.file_path.IsEmpty())
            {
                MLogErrorF(SceneAsset,"[GeometryAsset] 文件几何体缺少路径");
                return(false);
            }

            meta.source_path=spec.file_path;
            meta.asset_type =OS_TEXT("GeometryFile");

            if(!Init())
                return(false);

            // 停在 MetaOnly：等 GeometryStreamingSystem 提交读盘。
            return(true);
        }

        meta.asset_type=OS_TEXT("BuiltinGeometry");

        if(!Init())
            return(false);

        // 内置几何体没有磁盘负载 ⇒ 创建即 Resident，同一调用返回即可画。
        return OnLoadPayload();
    }

    bool GeometryAsset::SetupFromMiniPackFile(const OSString &filename,
                                              const GeometryVertexFormat &format)
    {
        if(filename.IsEmpty())
        {
            MLogErrorF(SceneAsset,"[GeometryAsset] SetupFromMiniPackFile 收到空文件名");
            return(false);
        }

        GeometryAssetSpec file_spec;

        file_spec.kind      =GeometryAssetKind::File;
        file_spec.file_path =filename;
        file_spec.name      =AnsiString(reinterpret_cast<const char *>(ToU8String(filename).c_str()));

        return SetupFromSpec(file_spec,&format);
    }

    bool GeometryAsset::SetupRuntimeShell(const GeometryVertexFormat &format,
                                          const AnsiString &resource_name)
    {
        if(!device)
        {
            MLogErrorF(SceneAsset,"[GeometryAsset] SetupRuntimeShell 时未绑定设备");
            return(false);
        }

        if(format.GetCount()==0)
        {
            MLogErrorF(SceneAsset,"[GeometryAsset] SetupRuntimeShell 得到空的顶点布局");
            return(false);
        }

        spec.kind = GeometryAssetKind::Builtin;
        spec.name = resource_name;

        vertex_format        = format;
        format_override_hash = 0;

        meta.asset_type = OS_TEXT("RuntimeGeometry");

        // 只初始化元数据：载荷由 AdoptRuntimeGeometry 随后的 CommitGeometry 提交。
        return Init();
    }

    void GeometryAsset::MarkAsyncRequested(const uint64 request_id)
    {
        async_requested =true;
        async_request_id=request_id;

        if(payload_state==PayloadState::MetaOnly
         ||payload_state==PayloadState::LoadFailed)
            payload_state=PayloadState::Loading;
    }

    void GeometryAsset::ClearAsyncRequest()
    {
        async_requested =false;
        async_request_id=0;

        if(payload_state==PayloadState::Loading)
            payload_state=PayloadState::MetaOnly;
    }

    bool GeometryAsset::CommitGeometry(Geometry *geo)
    {
        if(!geo)
        {
            FailAsyncLoad("CommitGeometry 收到空几何体");
            return(false);
        }

        // 准入关闭：后到的载荷一律由本函数处置，调用方返回后不再持有所有权。
        if(registry && !registry->AreAdmissionsOpen())
        {
            async_requested =false;
            async_request_id=0;

            if(registry->IsGPURetireOpen())
            {
                // 设备已证明可安全退休 ⇒ 销毁后到载荷是安全的。
                registry->RefuseAdmission("GeometryAsset::CommitGeometry(late)");
                GeometryFactoryInternal::Destroy(geo);
            }
            else
            {
                // 设备状态未证明 ⇒ 保活并上报（O1 = leak_and_report），绝不赌析构。
                registry->RetainRefusedGeometry(geo,"GeometryAsset::CommitGeometry(late)");
            }

            return(false);
        }

        // 句柄已进入退休流程 ⇒ geometry 已移交给退休记录，迟到提交绝不能写回本句柄。
        if(closing)
        {
            async_requested =false;
            async_request_id=0;

            if(registry && !registry->IsGPURetireOpen())
                registry->RetainRefusedGeometry(geo,"GeometryAsset::CommitGeometry(closing)");
            else
            {
                if(registry)
                    registry->RefuseAdmission("GeometryAsset::CommitGeometry(closing)");

                GeometryFactoryInternal::Destroy(geo);
            }

            return(false);
        }

        if(geometry)
        {
            // 同一句柄被提交两次（读盘与同步兜底撞车）：保留先到的那一份，丢弃后到的。
            MLogWarningF(SceneAsset,"[GeometryAsset] 重复提交几何体，忽略后到的（{}）",
                        reinterpret_cast<const char *>(GetResourceId().c_str()));

            if(!registry || registry->IsGPURetireOpen())
                GeometryFactoryInternal::Destroy(geo);
            else
                registry->RetainRefusedGeometry(geo,"GeometryAsset::CommitGeometry(duplicate)");

            return(true);
        }

        geometry        =geo;
        async_requested =false;
        async_request_id=0;
        payload_state   =PayloadState::Resident;

        return(true);
    }

    bool GeometryAsset::PublishGeometry(Geometry *geo)
    {
        return CommitGeometry(geo);
    }

    void GeometryAsset::FailAsyncLoad(const char *reason)
    {
        MLogErrorF(SceneAsset,"[GeometryAsset] 加载失败：{}（{}）",
                  reinterpret_cast<const char *>(GetResourceId().c_str()),
                  reason?reason:"未指明原因");

        geometry        =nullptr;
        async_requested =false;
        async_request_id=0;
        payload_state   =PayloadState::LoadFailed;
    }

    U8String GeometryAsset::MakeFormatOverrideSuffix(const GeometryVertexFormat *format_override)
    {
        if(!format_override || format_override->GetCount()==0)
            return U8String();

        U8String suffix(u8":fmt=");

        suffix+=ToU8String(AnsiString::numberOf(format_override->GetVertexInputHash()));
        return suffix;
    }

    U8String GeometryAsset::GetResourceId()const
    {
        U8String id;

        if(spec.kind==GeometryAssetKind::File)
        {
            if(spec.file_path.IsEmpty())
                return U8String();

            id=u8"geofile:";
            id+=ToU8String(spec.file_path);
        }
        else
        {
            id=u8"geo:";

            if(!spec.name.IsEmpty())
            {
                id+=U8String(u8"@");
                id+=ToU8String(AnsiString(spec.name));
            }
            else
            {
                // 无名内置几何体：退回形状名兜底。同一份 `GeometryAssetSpec` 的两次请求
                // 本来就该各自独立建几何，因此这里只要求「同一个句柄内稳定」。
                id+=ToU8String(AnsiString(hgl::serialize::EnumNameOf(spec.shape)));
            }
        }

        // 顶点布局参与身份：不同 `format_override` 的同一 source 不能共用一个句柄。
        if(format_override_hash!=0)
            id+=(u8":fmt=")+ToU8String(AnsiString::numberOf(format_override_hash));

        return id;
    }
}//namespace hgl::scene
