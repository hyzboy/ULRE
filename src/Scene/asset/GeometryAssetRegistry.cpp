#include<hgl/scene/asset/GeometryAssetRegistry.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include<hgl/core/AssetDomainFacade.h>
#include<hgl/scene/asset/GeometryAssetFile.h>
#include<hgl/scene/asset/GeometryPreset.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/asset/LoadedFile.h>
#include<hgl/core/ResourceRegistryTransaction.h>
#include<hgl/core/ResourceTelemetryLedger.h>
#include<hgl/scene/core/CredentialRetireBook.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/utf.h>
#include<hgl/vk/DeferredRetirementQueue.h>
#include<hgl/vk/Queue.h>



namespace hgl::scene
{
    namespace
    {
        bool IsTOMLPath(const OSString &filename)
        {
            return filename.EndsWithIgnoreCase(OS_TEXT(".toml"));
        }
    }//namespace

    uint64_t GeometryAssetRegistry::GetProvenCompletedEpoch() const
    {
        // 未绑定时返回 0：调用方据此退回「只在关闭静默点回收」，
        // 而不是把 0 当成一个真实水位线（0 会让所有有限阈值都显得「已完成」）。
        return retire_clock_queue ? retire_clock_queue->GetProvenCompletedSerial() : 0ull;
    }

    GeometryAsset *GeometryAssetRegistry::PeekGeometryAsset(const GeometryHandle handle)
    {
        return slot_map.PeekForDiagnostics(handle);
    }

    void GeometryAssetRegistry::InitHandleDomain()
    {
        // 本表是一个**独立的注册域**。同类型的两张表（或表销毁后重建）必须得到
        // 不同身份，否则跨表旧句柄会静默命中新表的对象。
        slot_map.BindDomain(
            GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        // fix-asset-object-shells：登记活信标，外壳据此在不接触本指针的前提下
        // 判断「注册表还在不在」。
        AssetDomainFacade::Get().Register(slot_map.GetDomain(), this);
    }

    GeometryAssetRegistry::GeometryAssetRegistry(vk::Device *dev,BufferManager *bm)
        :device(dev),buffer_manager(bm)
    {
        InitHandleDomain();
    }

    GeometryAssetRegistry::~GeometryAssetRegistry()
    {
        // 先注销活信标：外壳从这一刻起确定解析失败，绝不接触正在析构的本表。
        AssetDomainFacade::Get().Unregister(slot_map.GetDomain(), this);

        // 遥测：注销发布者，必须在槽表销毁前完成（账本登记的是槽表地址）。
        GetResourceTelemetryLedger().Unpublish(this);

        Clear();

        // 保活表里若仍有条目，说明关闭仲裁未证明设备静默（Clear 早退 / 闸门未开）。
        // 此时唯一安全动作是泄漏并上报，绝不在这里补一次 delete。
        if(retained_geometry.GetCount()>0)
        {
            if(IsGPURetireOpen())
                PumpRetainedGeometry();

            if(retained_geometry.GetCount()>0)
                MLogError(SceneAsset, u8"[GeometryAssetRegistry] 析构时仍有 %d 份拒绝退休的几何未回收"
                          u8"（leak_and_report）",retained_geometry.GetCount());
        }

        // 域随表关闭：表消失后，任何仍被别处持有的 GeometryHandle 都必须确定地
        // 解析失败，而不是读到旧表的槽位内存。
        slot_map.CloseDomain();
    }

    bool GeometryAssetRegistry::RegisterAsset(GeometryAsset *asset)
    {
        if(!asset)
            return(false);

        // 容器容量先备齐：提交之后的入表不允许再分配，否则「身份已发、表里没有」
        // 的窗口会重新出现。
        try
        {
            assets.Reserve(assets.GetCount()+1);
        }
        catch(...)
        {
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] 资产表扩容失败，资产未入表");
            return(false);
        }

        ResourceRegistryTransaction<GeometryAssetTag,GeometryAsset> tx;

        if(tx.PrepareUnnamed(slot_map,asset)!=RegistryPrepareResult::Ok)
        {
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] 几何身份预留失败，资产未入表");
            return(false);
        }

        if(!tx.Commit().IsValid())
        {
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] 几何身份提交被否决，资产未入表");
            return(false);
        }

        assets.Add(asset);

        GetResourceTelemetryLedger().Publish(this, slot_map,sizeof(GeometryAsset));
        return(true);
    }

    Geometry *GeometryAssetRegistry::AdoptLoadedGeometry(vk::Device *dev,BufferManager *bm,
                                                         Geometry *geometry,
                                                         const OSString &filename,
                                                         const GeometryVertexFormat &format,
                                                         const char *log_tag)
    {
        const char *tag = log_tag ? log_tag : "AdoptLoadedGeometry";

        if(!geometry)
            return(nullptr);

        // 准入已关：不再产生新的 GPU 依赖对象；后到的载荷由本表按闸门处置。
        if(!AdmissionsAllowed("GeometryAssetRegistry::AdoptLoadedGeometry"))
        {
            if(IsGPURetireOpen())
            {
                // 设备已证明可安全退休 ⇒ 销毁是安全的。
                GeometryFactoryInternal::Destroy(geometry);
            }
            else
            {
                // 设备状态未证明 ⇒ 保活并记账（O1 = leak_and_report）。
                RetainRefusedGeometry(geometry,"GeometryAssetRegistry::AdoptLoadedGeometry");
            }

            return(nullptr);
        }

        GeometryAsset *asset = new GeometryAsset(this,
                                                dev ? dev : device,
                                                bm ? bm : buffer_manager);

        const bool shell_ready = asset->SetupFromMiniPackFile(filename,format);

        if(!RegisterAsset(asset))
        {
            // 登记失败 ⇒ 资产没有入表也没有身份，所有权仍在本地。
            MLogError(SceneAsset, u8"%s: 几何资产登记失败（壳与几何就地销毁）",tag);
            delete asset;
            GeometryFactoryInternal::Destroy(geometry);
            return(nullptr);
        }

        if(!shell_ready)
        {
            // 壳已入表并由本表持有；几何还没提交给它 ⇒ 就地销毁。
            MLogError(SceneAsset, u8"%s: 几何资产壳装配失败",tag);
            GeometryFactoryInternal::Destroy(geometry);
            return(nullptr);
        }

        if(!asset->CommitGeometry(geometry))
        {
            MLogError(SceneAsset, u8"%s: 几何提交被拒绝（已按关闭状态处置）",tag);
            return(nullptr);
        }

        return asset->GetGeometry();
    }

    Geometry *GeometryAssetRegistry::AdoptRuntimeGeometry(Geometry *geometry,
                                                          const U8String &resource_id,
                                                          const char *log_tag)
    {
        const char *tag = log_tag ? log_tag : "AdoptRuntimeGeometry";

        if(!geometry)
            return(nullptr);

        if(!AdmissionsAllowed("GeometryAssetRegistry::AdoptRuntimeGeometry"))
        {
            if(IsGPURetireOpen())
                GeometryFactoryInternal::Destroy(geometry);
            else
                RetainRefusedGeometry(geometry,"GeometryAssetRegistry::AdoptRuntimeGeometry");

            return(nullptr);
        }

        // 同身份已有句柄 ⇒ 保留先到的，后到的按退休闸门处置。
        if(GeometryAsset *existing = FindByResourceId(resource_id))
        {
            MLogWarning(SceneAsset, u8"%s: 重复的运行期几何身份（%s），保留先到的那份",
                        tag,reinterpret_cast<const char *>(resource_id.c_str()));

            if(IsGPURetireOpen())
                GeometryFactoryInternal::Destroy(geometry);
            else
                RetainRefusedGeometry(geometry,"GeometryAssetRegistry::AdoptRuntimeGeometry(duplicate)");

            return existing->GetGeometry();
        }

        GeometryAsset *asset = new GeometryAsset(this,device,buffer_manager);

        if(!asset->SetupRuntimeShell(geometry->GetGeometryVertexFormat(),
                                     AnsiString(reinterpret_cast<const char *>(resource_id.c_str()))))
        {
            MLogError(SceneAsset, u8"%s: 运行期几何壳装配失败",tag);
            delete asset;

            if(IsGPURetireOpen())
                GeometryFactoryInternal::Destroy(geometry);
            else
                RetainRefusedGeometry(geometry,"GeometryAssetRegistry::AdoptRuntimeGeometry(shell)");

            return(nullptr);
        }

        if(!RegisterAsset(asset))
        {
            MLogError(SceneAsset, u8"%s: 几何资产登记失败（壳与几何就地销毁）",tag);
            delete asset;
            GeometryFactoryInternal::Destroy(geometry);
            return(nullptr);
        }

        if(!asset->CommitGeometry(geometry))
        {
            MLogError(SceneAsset, u8"%s: 几何提交被拒绝（已按关闭状态处置）",tag);
            return(nullptr);
        }

        return asset->GetGeometry();
    }

    Geometry *GeometryAssetRegistry::AdoptUniqueRuntimeGeometry(Geometry *geometry,const char *log_tag)
    {
        // 注册表只在主线程使用 ⇒ 普通静态计数器即可。
        static uint64 runtime_unique_serial = 0;
        ++runtime_unique_serial;

        const AnsiString id = AnsiString("runtime:unique:") + AnsiString::numberOf(runtime_unique_serial);

        return AdoptRuntimeGeometry(geometry,ToU8String(id),
                                    log_tag ? log_tag : "AdoptUniqueRuntimeGeometry");
    }

    bool GeometryAssetRegistry::RetireRuntimeGeometry(Geometry *geometry,const char *reason)
    {
        if(!geometry)
            return(false);

        for(GeometryAsset *asset:assets)
        {
            if(asset && asset->GetGeometry()==geometry)
                return BeginRetire(asset,reason ? reason : "GeometryAssetRegistry::RetireRuntimeGeometry");
        }

        return(false);
    }

    hgl::SlotReleaseResult GeometryAssetRegistry::InvalidateAssetIdentity(GeometryAsset *asset)
    {
        if(!asset)
            return(hgl::SlotReleaseResult::Released);

        // 先让身份失效，再让对象离开 assets：反过来的话，出表与消费方一次借用之间
        // 会出现「句柄仍然有效、对象已在退休队列里」的窗口。
        const GeometryHandle handle=slot_map.FindHandle(asset);

        if(!handle.IsValid())
            return(hgl::SlotReleaseResult::Released);   //从未入表：所有权仍在调用方，可自行销毁

        // 三态必须原样交回调用方：`DeferredUses` 意味着载荷被槽表扣留到最后一次 ReturnBorrow，
        // 此刻 delete 就是借用者手上的 UAF；`Failed` 意味着什么都没变（句柄仍 Alive），
        // 调用方必须整体放弃本次移交。旧实现用 `Release()` 且丢弃返回值 = 缺陷本身。
        GeometryAsset *handed_back=nullptr;
        return(slot_map.ReleaseSlot(handle,handed_back));
    }

    void GeometryAssetRegistry::RetainDeferredAsset(GeometryAsset *asset)
    {
        if(!asset)
            return;

        // 载荷没交还到本表手里 ⇒ 绝不能 delete。转入退休记录，由泵在槽表真正交还后销毁。
        // 池资源仍由 asset 自己的 Geometry 持有（末段随 ~GeometryAsset 一并归还），
        // 所以本记录不重复登记归还清单，直接置 RB_POOL_RELEASED_ALL：
        // 重复登记会让同一段行号被两个所有者各还一次。
        GeometryRetirePayload payload;
        GeometryRetireRecord record(asset,nullptr,nullptr,0,payload);

        record.SetBit(RB_POOL_RELEASED_ALL);
        record.identity_deferred = true;

        retiring.Add(record);
    }

    void GeometryAssetRegistry::RetainRefusedGeometry(Geometry *geometry,const char *what)
    {
        if(!geometry)
            return;

        const char *tag = what ? what : "GeometryAssetRegistry::RetainRefusedGeometry";

        // 拒绝必须可观测：保留既有的计数口径（关闭报告 / 契约测试都读它）。
        NoteRetireRefusal(tag);

        // 设备已证明可安全退休 ⇒ 就地销毁是安全的。
        if(IsGPURetireOpen())
        {
            GeometryFactoryInternal::Destroy(geometry);
            return;
        }

        // 设备状态未证明 ⇒ 保活。绝不在此 delete，也绝不丢弃指针（O1 = leak_and_report）。
        retained_geometry.Add(geometry);

        MLogWarning(SceneAsset, u8"[GeometryAssetRegistry] 拒绝退休的几何已保活（%d 份）: %s",
                    retained_geometry.GetCount(),tag);
    }

    void GeometryAssetRegistry::PumpRetainedGeometry()
    {
        if(retained_geometry.GetCount()==0 || !IsGPURetireOpen())
            return;

        for(Geometry *geometry:retained_geometry)
            GeometryFactoryInternal::Destroy(geometry);

        retained_geometry.Clear();
    }

    void GeometryAssetRegistry::ReclaimDeferredIdentities()
    {
        // 槽表只在「最后一次借用归还」之后才把载荷放进 pending_released。
        // 注意这与 `PendingReleaseTaskCount()`（GPU 退休环的待办）是两套东西，不可混用。
        ValueArray<GeometryAsset *> handed_back;
        slot_map.TakePendingReleased(handed_back);

        for(GeometryAsset *asset:handed_back)
        {
            if(!asset)
                continue;

            bool claimed=false;

            for(GeometryRetireRecord &record:retiring)
            {
                if(record.asset==asset)
                {
                    record.identity_deferred=false;   //借用已全部归还 ⇒ ⓪ 不再拦，末段可以销毁
                    claimed=true;
                    break;
                }
            }

            if(claimed)
                continue;

            // 没有退休记录认领它。若它仍在 assets 里，所有权还在那条路径上（Clear/BeginRetire
            // 会按三态结论处置），这里绝不能抢先 delete —— 否则就是双重释放。
            bool still_owned=false;

            for(GeometryAsset *listed:assets)
            {
                if(listed==asset)
                {
                    still_owned=true;
                    break;
                }
            }

            if(still_owned)
                continue;

            // 既不在退休表也不在 assets：本表是它唯一的所有者，且借用已全部归还 ⇒ 销毁安全。
            // 留着不删就是静默泄漏（例如封缄之后才归还的载荷）。
            delete asset;
        }
    }

    GeometryAsset *GeometryAssetRegistry::FindByResourceId(const U8String &resource_id)const
    {
        if(resource_id.IsEmpty())
            return(nullptr);

        for(GeometryAsset *asset:assets)
        {
            if(!asset)
                continue;

            if(asset->GetResourceId()==resource_id)
                return asset;
        }

        return(nullptr);
    }

    GeometryAsset *GeometryAssetRegistry::CreateUniqueFromSpec(const GeometryAssetSpec &spec,
                                                               const GeometryVertexFormat *format_override)
    {
        if(!AdmissionsAllowed("GeometryAssetRegistry::CreateUniqueFromSpec"))
            return(nullptr);

        if(!device)
        {
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] 未绑定设备，无法创建几何资产");
            return(nullptr);
        }

        GeometryAsset *asset=new GeometryAsset(this,device,buffer_manager);

        if(!asset)
            return(nullptr);

        if(!asset->SetupFromSpec(spec,format_override))
        {
            delete asset;
            return(nullptr);
        }

        // 身份登记失败 ⇒ 资产没有入表，所有权仍在这里，必须自行销毁（失败回滚）。
        if(!RegisterAsset(asset))
        {
            delete asset;
            return(nullptr);
        }

        return asset;
    }

    GeometryAsset *GeometryAssetRegistry::GetOrCreateFromSpec(const GeometryAssetSpec &spec,
                                                              const GeometryVertexFormat *format_override)
    {
        // builtin 的身份由名字/形状决定，可在创建前算出；file 的身份是路径。
        // 用一次性句柄算身份太重：直接按 path 或 name/shape 内联比较。
        //
        // 顶点格式参与身份：共享顶点池接管布局时 `format_override` 不生效（与
        // `GeometryAsset::SetupFromSpec` 同一判据），此时后缀为空 ⇒ 仍按 source 归并。
        const U8String format_suffix = GetSharedCreater()
            ? U8String()
            : GeometryAsset::MakeFormatOverrideSuffix(format_override);

        if(spec.kind==GeometryAssetKind::File && !spec.file_path.IsEmpty())
        {
            U8String uri(u8"geofile:");

            uri+=ToU8String(spec.file_path);
            uri+=format_suffix;

            if(GeometryAsset *found=FindByResourceId(uri))
                return found;
        }
        else if(!spec.name.IsEmpty())
        {
            U8String uri(u8"geo:@");

            uri+=ToU8String(AnsiString(spec.name));
            uri+=format_suffix;

            if(GeometryAsset *found=FindByResourceId(uri))
                return found;
        }

        return CreateUniqueFromSpec(spec,format_override);
    }

    GeometryAsset *GeometryAssetRegistry::GetOrLoad(const OSString &filename,
                                                    const GeometryVertexFormat *format_override)
    {
        if(filename.IsEmpty())
        {
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] GetOrLoad 收到空文件名");
            return(nullptr);
        }

        if(!device)
        {
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] 未绑定设备，无法加载几何资产");
            return(nullptr);
        }

        if(IsTOMLPath(filename))
        {
            GeometryAssetSpec spec;

            if(!LoadGeometryAssetSpecFromTOML(filename,spec))
                return(nullptr);

            // 规约里的 file 路径是**相对资产文件**的，交给调用方保证工作目录；
            // 这与 `.recipe.toml` 里纹理路径的约定一致。
            return GetOrCreateFromSpec(spec,format_override);
        }

        // 裸 `.geo`：按路径去重后建一个 MetaOnly 句柄，等流送系统读盘。
        U8String uri(u8"geofile:");

        uri+=ToU8String(filename);

        if(GeometryAsset *found=FindByResourceId(uri))
            return found;

        if(!AdmissionsAllowed("GeometryAssetRegistry::GetOrLoad"))
            return(nullptr);

        GeometryAsset *asset=new GeometryAsset(this,device,buffer_manager);

        if(!asset)
            return(nullptr);

        const GeometryVertexFormat format = format_override
            ? *format_override
            : GetStandardGeometryVertexFormat();

        if(!asset->SetupFromMiniPackFile(filename,format))
        {
            delete asset;
            return(nullptr);
        }

        if(!RegisterAsset(asset))
        {
            delete asset;
            return(nullptr);
        }

        return asset;
    }

    GeometryAsset *GeometryAssetRegistry::GetOrLoadURI(const OSString &uri,
                                                      const GeometryVertexFormat *format_override)
    {
        if(uri.IsEmpty())
        {
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] GetOrLoadURI 收到空 URI");
            return(nullptr);
        }

        const asset::AssetURI parsed = asset::AssetURI::Parse(uri,asset::AssetType::Geometry);

        // 类型段写的是别的资产（`tex:...`）⇒ 走错门了，明确报错而不是当路径去读盘。
        if(parsed.HasType() && parsed.type != asset::AssetType::Geometry)
        {
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] URI 类型不是几何：%s（实际 gtype=\"%s\"）",
                      asset::AssetURISegmentToAnsi(uri).c_str(),
                      asset::GetAssetTypeName(parsed.type));
            return(nullptr);
        }

        if(parsed.IsBuiltin())
        {
            const GeometryAssetSpec *spec = GeometryPresetLibrary::Instance().Get(
                asset::AssetURISegmentToAnsi(parsed.target));

            if(!spec)
            {
                MLogError(SceneAsset, u8"[GeometryAssetRegistry] 内置几何预设不存在：%s",
                          asset::AssetURISegmentToAnsi(parsed.target).c_str());
                return(nullptr);
            }

            // 内置几何是内存规约 ⇒ 建出来即 Resident，没有流送窗口。
            return GetOrCreateFromSpec(*spec,format_override);
        }

        if(parsed.source == asset::AssetSourceKind::RenderTarget)
        {
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] 几何不支持 rt: 来源：%s",
                      asset::AssetURISegmentToAnsi(uri).c_str());
            return(nullptr);
        }

        // 其余全部按路径处理：`file:` 显式来源与裸路径在这里合流。
        return GetOrLoad(parsed.target,format_override);
    }

    int GeometryAssetRegistry::GetPendingCount()const
    {
        int count=0;

        for(GeometryAsset *asset:assets)
        {
            if(asset && !asset->IsReady() && !asset->IsAsyncRequested())
                ++count;
        }

        return(count);
    }

    int GeometryAssetRegistry::GetResidentCount()const
    {
        int count=0;

        for(GeometryAsset *asset:assets)
        {
            if(asset && asset->IsReady())
                ++count;
        }

        return(count);
    }

    bool GeometryAssetRegistry::BeginRetire(GeometryAsset *asset,const char *reason)
    {
        if(!asset)
            return(false);

        // 幂等：已在退休流程中就直接受理成功，绝不重复快照。重复快照会把已归还的行号
        // 再记一遍 ⇒ 同一段被两个所有者归还 ⇒ 行号被复用给新几何体后旧记录还会再还一次。
        if(asset->IsClosing())
        {
            for(const GeometryRetireRecord &record:retiring)
            {
                if(record.asset==asset)
                    return(true);
            }

            MLogError(SceneAsset, u8"[GeometryAssetRegistry] 句柄已标记退休却不在 retiring 表中（reason=%s）",
                      reason ? reason : "?");
            return(false);
        }

        // rh4-pc-3：依赖普查（身份级，两段式）。第一段在任何闸门判定之前取快照，
        // 第二段紧接在身份失效之前复检 —— 中间隔着 `RetireAllowed` /
        // `SingleAssetUnloadAllowed` 两次会记账并可能告警的调用，那段时间里新插入的
        // 依赖者（含「解除一个、补上另一个」的等量替换）必须被拒，而不是放行一次
        // 已经受理的卸载把仍被图元需要的几何拿走。
        //
        // 未绑定图 / 资产从未入表 ⇒ 没有可被依赖的身份，跳过普查（接入前行为逐字不变）。
        const GeometryHandle retire_handle=dependency_graph?HandleOf(asset):GeometryHandle();
        ResourceDependencyGraph::DependencySet prepared;

        if(retire_handle.IsValid())
        {
            hgl::UnloadAdmission admission=hgl::UnloadAdmission::Allowed;
            prepared=unload_admission.PrepareSet(ResourceRef::Of(retire_handle),admission);

            if(hgl::UnloadAdmission::Allowed!=admission)
            {
                ++refuse_dependents;
                MLogError(SceneAsset, u8"[GeometryAssetRegistry] 仍有依赖者，拒绝退休（reason=%s，admission=%d）："
                          u8"图元等消费者还指着这份几何，身份与载荷原样保留",
                          reason ? reason : "?",(int)admission);
                return(false);
            }
        }

        // 闸门未开 ⇒ 记账（`RetireAllowed` 自带一次性日志）并原样保留句柄，不做任何移交。
        if(!RetireAllowed(reason))
            return(false);

        // R4-e：首版 pin 模式。覆盖未满 ⇒ 单资产卸载/替换明确拒绝并计数。
        if(!SingleAssetUnloadAllowed(reason))
        {
            // S3：拒绝不等于丢弃。把句柄 park 进凭据簿，等帧提交完成后由渲染层带 token 重放
            // （`RetireGeometryAssetByCredential`）。未绑定簿 / 句柄不可解析 ⇒ 旧行为：拒绝且不留痕。
            const GeometryHandle park_handle = retire_handle.IsValid() ? retire_handle : HandleOf(asset);

            if(credential_retire_book && park_handle.IsValid())
                credential_retire_book->ParkGeometry(park_handle);

            return(false);
        }

        // rh4-pc-3：第二段复检。条数**或**指纹任一变化即拒绝，原状保留（此刻尚未
        // 触碰身份与载荷，拒绝是零代价的）。
        if(retire_handle.IsValid()&&
           hgl::UnloadAdmission::Allowed!=unload_admission.CommitSet(ResourceRef::Of(retire_handle),prepared))
        {
            ++refuse_dependents;
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] 普查与移交之间依赖集合发生变化，拒绝退休（reason=%s）",
                      reason ? reason : "?");
            return(false);
        }

        // 身份先失效，再动任何载荷：退休是「卸载/替换」的唯一咽喉，身份表必须与
        // `assets` 同步进入同一状态真源。三态结论决定本次移交能不能继续：
        //   Released     ⇒ 载荷已交还本表，照常移交；
        //   DeferredUses ⇒ 仍有借用在手，载荷被槽表扣留 ⇒ 记录置 identity_deferred，泵停步等归还；
        //   Failed       ⇒ 什么都没变（句柄仍 Alive）⇒ 整体拒绝，绝不留半移交状态。
        const hgl::SlotReleaseResult identity = InvalidateAssetIdentity(asset);

        if(hgl::SlotReleaseResult::Failed == identity)
        {
            MLogError(SceneAsset, u8"[GeometryAssetRegistry] 身份失效失败，拒绝退休（reason=%s）："
                      u8"句柄仍可解析，资产原样保留在 assets",
                      reason ? reason : "?");
            return(false);
        }

        // 移交顺序不能反：`DetachRetirePayload` 会把池字段清空，池指针与代必须在移交前取。
        Geometry *  geometry    = asset->DetachGeometryForRetire();
        GlobalSSBOBufferRegistry *pool = geometry ? geometry->GetMeshDrawParamsRegistry() : nullptr;
        uint64_t    generation  = geometry ? geometry->GetOwnerGeneration() : 0;

        GeometryRetirePayload payload;

        if(geometry)
            geometry->DetachRetirePayload(payload);

        GeometryRetireRecord record(asset,geometry,pool,generation,payload);

        // 借用仍在手 ⇒ 槽表扣留了载荷，本记录只是「逻辑上的所有者」。
        // 末段销毁必须等 ReclaimDeferredIdentities() 接回载荷并清位之后才允许发生。
        record.identity_deferred = (hgl::SlotReleaseResult::DeferredUses == identity);

        // 有界退休（R5-c 引入，S1 起仅在门禁被显式解除时才登记）：把「最早可回收」
        // 绑定到引用归零那一刻的提交时钟。
        // 注意「归零后不会再有新引用」这个前提**未被证明**：归零时可能仍有已录制未提交的命令，
        // 其它队列/其它帧槽的提交也不在这个计数器的序号域里。所以真正的把关在泵那侧 ——
        // `IsBoundedRetireEvidenceActive()` 为 false 时水印恒为 0，有限阈值一律追不平（等价于 pin）。
        // 拿不到时钟（未绑定队列 / 队列尚未注册环 ⇒ 计数恒 0）⇒ 保持 UINT64_MAX：
        // 也就是退回「只在关闭静默点回收」，绝不能凭空造一个 0 或帧计数当凭据。
        //
        // S3：本次受理带凭据 ⇒ 阈值由**这份 token 的提交序号**派生，而不是读一个会被后续
        // 提交推进的队列计数器。两者必须同源：阈值与完成证明都来自同一个不可变 token，
        // 才不会出现「阈值来自 A 次提交、证明来自 B 次提交」的错配。
        // 有限阈值同时是池侧的归还条件（`ReleaseRowRange` 的 ready_epoch），所以凭据记录
        // 绝不能退回 UINT64_MAX —— 那等于受理之后永久 pin。
        if(pending_retire_credential.IsValid())
        {
            record.credential  = pending_retire_credential;
            record.ready_epoch = GeometryRetireEpochFromSubmit(pending_retire_credential.submit_serial);
        }
        else if(retire_clock_queue)
            record.ready_epoch = GeometryRetireEpochFromSubmit(retire_clock_queue->GetSubmitCount());

        if(!payload.HasPoolResources())
            record.SetBit(RB_POOL_RELEASED_ALL);    //本就无池资源：①②③④ 空转即完成

        // 先入 retiring 再出 assets：反过来会让「已从 assets 删除」的记录无处可寻。
        retiring.Add(record);

        for(int i=0;i<assets.GetCount();++i)
        {
            if(assets[i]==asset)
            {
                assets.DeleteSwap(i);
                break;
            }
        }

        PumpGeometryRetirement();
        return(true);
    }

    int GeometryAssetRegistry::PumpGeometryRetirement(const int max_records,
                                                      const vk::SubmissionCompletionOracle *oracle)
    {
        // 每轮第一步：闸门已开则销毁拒绝退休期间保活的几何；未开则原样保留。
        // 必须排在早退之前 —— 否则「只有保活项、没有退休记录」的那一轮永远不会冲刷。
        PumpRetainedGeometry();

        // 每轮第二步：接回槽表真正交还的载荷（最后一次借用已归还），解除对应记录的
        // identity_deferred。必须排在「退休表为空就早退」之前 —— 否则封缄之后才归还的
        // 载荷永远没人接，既是泄漏也让 BorrowHeld 记录无从恢复。
        ReclaimDeferredIdentities();

        if(0 == retiring.GetCount())
            return(0);

        ++retire_pump_rounds;

        int removed = 0;
        int visited = 0;

        // 运行期凭据（R5-c 引入，S1 起默认不采信）：取一次本轮的水印，整轮共用 —— 同一次泵内
        // 不同记录必须看到同一个「已证明完成」视图，否则排在后面的记录会因为前面推进耗时而被多放行。
        //
        // S1：只有 `IsBoundedRetireEvidenceActive()`（门禁已解除 && 时钟已绑定）时才读水印。
        // 生产路径没有任何代码解除门禁 ⇒ 运行期恒为 false，此时喂 0：
        // 有限阈值必然 >= 1（`GeometryRetireEpochFromSubmit` 只在 submit>0 时产有限值），
        // pin 阈值是 `UINT64_MAX`，两者都不会被 0 追平 ⇒ 本轮只可能由关闭期成对静默证据放行。
        // 附带收益：门禁未解除时不会解引用那个可能已随 RT 重建失效的裸 `Queue*`。
        const uint64_t proven_completed_epoch = IsBoundedRetireEvidenceActive() ? GetProvenCompletedEpoch() : 0ull;

        // 倒序推进：出表用 DeleteSwap，倒序遍历保证被换到当前位置的元素只是延后一轮，
        // 既不会被跳过，也不会被同轮重复推进。
        for(int i=retiring.GetCount(); i>0; )
        {
            --i;

            // 成本护栏（R5-d）：到上限即停，剩下的留到下一帧。计数进 budget 桶，
            // 好让「泵一直在跑但一帧只推进一部分」这件事可观测，而不是看起来像卡住。
            if(visited >= max_records)
            {
                ++retire_budget_hits;
                break;
            }

            ++visited;

            GeometryRetireRecord &record = retiring[i];
            GeometryRetireGate    gate;

            // S3：带凭据的记录先问一次完成证明，再交给 Advance。
            //
            // 置位后单调不回退 —— 完成证明是不可撤销的事实，下一帧 oracle 换成别的队列实例
            // （或 RT 重建导致 Unknown）都不该把已经证明过的完成撤回。
            // oracle 为空 / token 无效 / 非 Complete ⇒ 保持 false，⓪ 继续拒绝（fail-closed）。
            // 只查尚未证明的记录：已证明的不必每帧再问一次 tracker。
            if(oracle && record.credential.IsValid() && !record.credential_proven)
                record.credential_proven = (vk::SubmissionCompletion::Complete == oracle->Query(record.credential));

            const bool progressed = GeometryRetireAdvance(record,&gate,proven_completed_epoch);

            if(GeometryRetireGate::Ready != gate)
            {   //⓪ 拦下：没有任何归还发生。可恢复/永久分开记账，供关闭报告分辨「等一下就好」和「永远还不掉」。
                if(GeometryRetireGate::PoolRetireClosed == gate)  ++retire_block_retire;
                else if(GeometryRetireGate::BorrowHeld == gate)   ++retire_block_borrow;
                else                                              ++retire_block_pool;
            }
            else if(!progressed && !GeometryRetireIsComplete(record))
            {   //⓪ 放行但①~④某步失败（失败日志在归还函数内已发）
                ++retire_block_step;
            }

            if(GeometryRetireIsComplete(record))
            {
                retiring.DeleteSwap(i);
                ++removed;
                ++retire_pump_released;
            }
        }

        return(removed);
    }

    // 无 oracle 的旧入口：只走关闭期成对静默 / legacy 水位两条通道，凭据记录必然停在 ⓪。
    // 关闭序列与 Clear() 末尾用的就是它 —— 那时设备已静默，不需要再问完成证明。
    int GeometryAssetRegistry::PumpGeometryRetirement(const int max_records)
    {
        return PumpGeometryRetirement(max_records,nullptr);
    }

    bool GeometryAssetRegistry::RetireGeometryAssetByCredential(const GeometryHandle handle,
                                                                const vk::GpuSubmissionToken &credential,
                                                                const char *reason)
    {
        if(!handle.IsValid() || !credential.IsValid())
            return(false);      //没有不可变凭据就不受理：退回 pin 比「凭水位放行」安全

        GeometryBorrow borrow = BorrowGeometry(handle);
        if(!borrow)
            return(false);      //句柄已失效/换代：调用方（句柄簿）据此摘除请求

        // 凭据只在本次 BeginRetire 期间可见，落进记录后立刻清空 —— 避免下一条走普通
        // BeginRetire 的资产误继承别人的提交凭据。
        pending_retire_credential = credential;
        const bool accepted = BeginRetire(borrow.Get(),reason);
        pending_retire_credential.Reset();

        return(accepted);
    }

    int GeometryAssetRegistry::SealOutstandingRetirements(const char *why)
    {
        const int count = retiring.GetCount();

        if(0 == count)
            return(0);

        // 封缄 = 抹掉注册表指针。此后 ⓪ 恒为 PoolMissing ⇒ 再没有任何路径能按旧行号写池，
        // 注册表可以放心随模块销毁；代价是这些行号计入残留（O1 = leak_and_report）。
        for(GeometryRetireRecord &record:retiring)
        {
            record.pool      = nullptr;
            record.last_gate = static_cast<uint8_t>(GeometryRetireGate::PoolMissing);
        }

        MLogError(SceneAsset, u8"[GeometryAssetRegistry] %d 条退休记录未走完，已封缄注册表指针并按 leak_and_report "
                  u8"保留（原因=%s，闸门关闭 %u 次，注册表缺失/换代 %u 次，归还失败 %u 次）",
                  count,
                  why ? why : "close",
                  retire_block_retire,retire_block_pool,retire_block_step);

        return(count);
    }

    bool GeometryAssetRegistry::SingleAssetUnloadAllowed(const char *reason)
    {
        // S3：本次受理携带不可变提交凭据 ⇒ 只对这一次放行，全局门禁标志不动。
        // 没有凭据的入口（引用归零回调、替换、测试）照旧被拒 —— 开闸是 per-request 的，
        // 不是 per-registry 的，所以「拿到队列」永远不等于「解除门禁」。
        if(pending_retire_credential.IsValid())
            return(true);

        if(geometry_unload_gate_open.load())
            return(true);

        ++refuse_single_unload;

        // exchange 而非「读后写」：并发下仍然只告警一次，且不会两边都判到未告警
        if(!single_unload_warned.exchange(true))
        {
            MLogWarning(SceneAsset, u8"[GeometryAssetRegistry] 单资产卸载被拒：运行期退休凭据尚未成立"
                        u8"（reason=%s）。几何体随 DeviceOwner 关闭序列在证明静默的点上排空；"
                        u8"S1 起本门禁没有任何自动解除路径（绑定队列 ≠ GPU 静默证明），"
                        u8"只有 owner 在凭据（S3）落地后显式调用 OpenGeometryUnloadGate 才会放行。",
                        reason ? reason : "null");
        }

        return(false);
    }

    void GeometryAssetRegistry::OpenGeometryUnloadGate()
    {
        if(geometry_unload_gate_open.load())
            return;

        geometry_unload_gate_open = true;

        MLogWarning(SceneAsset, u8"[GeometryAssetRegistry] 单资产卸载门禁被显式解除（owner/测试接线）。"
                    u8"此后 BeginRetire 会登记「归零时提交数 + 宽限」的有界阈值，"
                    u8"泵按 GetProvenCompletedSerial 放行回收 —— 该证据在 S3 之前**未被证明**"
                    u8"（不覆盖已录制未提交的命令，也不覆盖其它队列/其它帧槽的序号域）。"
                    u8"若时钟未绑定或有界证据未生效，记录仍退回 pin（leak_and_report）。");
    }

    void GeometryAssetRegistry::Clear()
    {
        // R2-C：设备状态未证明可安全退休时，一个句柄都不销毁 —— 析构不是安全机制。
        // 指针原样保留在表里（O1 = leak_and_report），关闭报告负责将本表计入残留。
        if(!RetireAllowed("GeometryAssetRegistry::Clear"))
            return;

        // R4-e：关闭排空不经 BeginRetire（下面直接 delete 句柄），所以 pin 模式不需要豁免，
        // 被 pin 住的句柄只是留在 `assets` 里，到这里照常销毁。

        // 逐条让身份失效并取回三态结论，再按结论分流。顺序不可换：反过来的话，delete 与
        // 消费方一次借用之间会出现「句柄仍然有效、对象已没了」的窗口。
        //
        // 为什么不用一次 `InvalidateAll()` 就动手：它只给出聚合结果，**无法分辨哪一条载荷
        // 仍被借用扣留**（扣留的载荷留在槽里，既不交出也不进 pending_released）。
        // 而「借用持有期不得物理销毁」必须按条判定，否则就是 rh4-pc-2 修掉的 UAF。
        for(GeometryAsset *asset:assets)
        {
            if(!asset)
                continue;

            const hgl::SlotReleaseResult identity=InvalidateAssetIdentity(asset);

            if(hgl::SlotReleaseResult::Released==identity)
            {   //句柄析构会把各自的 Geometry 带走（见 GeometryAsset::~GeometryAsset）。
                delete asset;
                continue;
            }

            // DeferredUses：载荷被槽表扣留，最后一次借用归还时才交出；
            // Failed：身份/容量未能变更，所有权尚未明确交回。
            // 两者都不得在此 delete —— 转入退休记录，由泵接回载荷后销毁；
            // 接不回来的（例如 Failed）随注册器消失，计入残留（O1 = leak_and_report）。
            RetainDeferredAsset(asset);
        }

        assets.Clear();

        // 兜底：在途预留等不在 `assets` 里的槽位同样必须失效。放在按条分流之后，
        // 因为上面已经逐条判定过所有权，这里不会再产生「谁该销毁」的歧义。
        slot_map.InvalidateAll();

        // R4-b/R4-c：受理过退休的句柄已经不在 `assets` 里，必须单独排空。
        // 走不完的记录（注册表已换代等）封缄后原样留在表里随注册器消失：宁可泄漏也不按旧行号归还。
        PumpGeometryRetirement();
        PumpRetainedGeometry();
        SealOutstandingRetirements("GeometryAssetRegistry::Clear");
    }
}//namespace hgl::scene
