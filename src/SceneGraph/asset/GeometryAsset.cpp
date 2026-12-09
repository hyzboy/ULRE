#include<hgl/graph/asset/GeometryAsset.h>
#include<hgl/graph/asset/GeometryAssetRegistry.h>
#include<hgl/graph/asset/GeometryAssetFile.h>
#include<hgl/graph/geo/VKGeometry.h>
#include<hgl/graph/geo/GeometryCreater.h>
#include<hgl/log/Log.h>
#include<hgl/utf.h>

namespace hgl::graph
{
    GeometryAsset::GeometryAsset(GeometryAssetRegistry *reg,VulkanDevice *dev,BufferManager *bm)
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
            registry->NoteRetireRefusal("GeometryAsset::~GeometryAsset");
            return;
        }

        if(geometry)
        {
            delete geometry;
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
            // 共享顶点池优先：布局由创建器决定，写进它自己那套 VDM/缓冲。
            GeometryCreater *creater=registry?registry->GetSharedCreater():nullptr;

            Geometry *geo=creater
                ?CreateGeometryFromSpec(creater,spec)
                :CreateGeometryFromSpec(device,
                                        buffer_manager,
                                        spec,
                                        &vertex_format);

            if(!geo)
            {
                GLogError(u8"[GeometryAsset] 内置几何体创建失败（%s）",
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
            GLogError(u8"[GeometryAsset] 几何文件加载失败（%s）",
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
            delete geometry;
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
            GLogError(u8"[GeometryAsset] SetupFromSpec 时未绑定设备");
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
                : GetStandardGeometryVertexFormat(spec.NormalFormat()));

        // 共享顶点池接管布局时 `format_override` 不生效 ⇒ 身份也不该带格式后缀，
        // 否则同一布局会被拆成多份几何。
        format_override_hash = creater ? 0 : (
            (format_override && format_override->GetCount()>0)
                ? format_override->GetVertexInputHash()
                : 0);

        if(vertex_format.GetCount()==0)
        {
            GLogError(u8"[GeometryAsset] SetupFromSpec 得到空的顶点布局");
            return(false);
        }

        if(spec.kind==GeometryAssetKind::File)
        {
            if(spec.file_path.IsEmpty())
            {
                GLogError(u8"[GeometryAsset] 文件几何体缺少路径");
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
            GLogError(u8"[GeometryAsset] SetupFromMiniPackFile 收到空文件名");
            return(false);
        }

        GeometryAssetSpec file_spec;

        file_spec.kind      =GeometryAssetKind::File;
        file_spec.file_path =filename;
        file_spec.name      =AnsiString(reinterpret_cast<const char *>(ToU8String(filename).c_str()));

        return SetupFromSpec(file_spec,&format);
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

    GeometryCommit GeometryAsset::CommitAsyncGeometry(Geometry *geo)
    {
        if(!geo)
        {
            FailAsyncLoad("CommitAsyncGeometry 收到空几何体");
            return(GeometryCommit::CallerDeletes);
        }

        // R2-C：流送线程的迟到提交不得让已退休的句柄复活。
        // R4-pre-a：处置不变，但「谁负责 delete」改由返回值明说，内部一律不 delete ——
        // 旧实现在退休已开的分支自己 delete 又返回 false，调用点再 delete = 双重释放。
        if(registry && !registry->AreAdmissionsOpen())
        {
            async_requested =false;
            async_request_id=0;

            if(registry->IsGPURetireOpen())
            {
                // 设备状态已证明可安全退休 ⇒ 丢弃后到的几何体是安全的，交给调用方删。
                registry->RefuseAdmission("GeometryAsset::CommitAsyncGeometry(late)");
                return(GeometryCommit::CallerDeletes);
            }

            // 退休也已关闭 ⇒ 既不提交也不删除，保留对象并记账（不赌设备状态）。
            registry->NoteRetireRefusal("GeometryAsset::CommitAsyncGeometry(late)");
            return(GeometryCommit::RegistryRetains);
        }

        // R4-b：句柄已进入退休流程 ⇒ `geometry` 已移交给退休记录，迟到提交绝不能写回本句柄
        // （否则同一个 Geometry 同时被记录与句柄拥有，必然双重释放）。后到的那份按退休闸门处置。
        if(closing)
        {
            async_requested =false;
            async_request_id=0;

            if(registry && !registry->IsGPURetireOpen())
            {
                registry->NoteRetireRefusal("GeometryAsset::CommitAsyncGeometry(closing)");
                return(GeometryCommit::RegistryRetains);
            }

            if(registry)
                registry->RefuseAdmission("GeometryAsset::CommitAsyncGeometry(closing)");

            return(GeometryCommit::CallerDeletes);
        }

        if(geometry)
        {
            // 同一句柄被提交两次（读盘与同步兜底撞车）：保留先到的那一份，丢弃后到的。
            GLogWarning(u8"[GeometryAsset] 重复提交几何体，忽略后到的（%s）",
                        reinterpret_cast<const char *>(GetResourceId().c_str()));

            if(!registry || registry->IsGPURetireOpen())
            {
                delete geo;
            }
            else
            {
                // 后到的那份同样可能已建好 GPU 资源：退休未开就保活 + 记账（O1）。
                registry->NoteRetireRefusal("GeometryAsset::CommitAsyncGeometry(duplicate)");
            }

            return(GeometryCommit::Committed);
        }

        geometry        =geo;
        async_requested =false;
        async_request_id=0;
        payload_state   =PayloadState::Resident;

        return(GeometryCommit::Committed);
    }

    bool GeometryAsset::PublishGeometry(Geometry *geo)
    {
        const GeometryCommit commit = CommitAsyncGeometry(geo);

        // 三态里只有 CallerDeletes 要求本函数删除；RegistryRetains 必须撒手（已记账保活）。
        if(commit == GeometryCommit::CallerDeletes)
            delete geo;

        return(commit == GeometryCommit::Committed);
    }

    void GeometryAsset::FailAsyncLoad(const char *reason)
    {
        GLogError(u8"[GeometryAsset] 加载失败：%s（%s）",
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
}//namespace hgl::graph
