#include<hgl/graph/asset/PrimitiveAssetRegistry.h>
#include<hgl/core/ResourceTelemetryLedger.h>
#include<hgl/core/ResourceRegistryTransaction.h>
#include<hgl/graph/asset/PrimitiveAssetFile.h>
#include<hgl/graph/asset/GeometryAssetRegistry.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/mtl/MaterialRecipeRegistry.h>
#include<hgl/filesystem/Path.h>
#include<hgl/log/Log.h>
#include<hgl/utf.h>

namespace hgl::graph
{
    namespace
    {
        /// 相对 `geometry` 路径按 TOML 所在目录解析；绝对路径原样返回。
        OSString ResolveRelative(const OSString &base_dir,const OSString &path)
        {
            if(base_dir.IsEmpty()||path.IsEmpty())
                return path;

            // Windows 盘符绝对路径 / 以分隔符开头都视为绝对路径。
            const os_char first=path.c_str()[0];

            if(first==OS_TEXT('/')||first==OS_TEXT('\\'))
                return path;

            if(path.Length()>1&&path.c_str()[1]==OS_TEXT(':'))
                return path;

            return (hgl::filesystem::Path(base_dir)/path).ToOSString();
        }
    }//namespace

    PrimitiveAssetRegistry::~PrimitiveAssetRegistry()
    {
        // 遥测：注销发布者，必须在槽表销毁前完成（账本登记的是槽表地址）。
        GetResourceTelemetryLedger().Unpublish(this);

        Clear();

        // 借用已归还的推迟条目在域关闭前收敛（先摘边、再销毁）。
        ReapDeferredEntries();

        // R1：owner 消失后，旧 PrimitiveHandle 必须确定地解析失败。
        slot_map.CloseDomain();
    }

    PrimitiveAssetRegistry::Entry *PrimitiveAssetRegistry::FindEntry(const U8String &resource_id)const
    {
        if(resource_id.IsEmpty())
            return(nullptr);

        for(Entry *entry:entries)
        {
            if(entry&&entry->resource_id==resource_id)
                return(entry);
        }

        return(nullptr);
    }

    PrimitiveAssetRegistry::Entry *PrimitiveAssetRegistry::BuildEntry(const PrimitiveAssetSpec &spec,
                                                                      const U8String &resource_id)
    {
        // R2-C：准入已关 ⇒ 不再装配新条目（返回 nullptr，调用方已按失败处理）。
        if(!AdmissionsAllowed("PrimitiveAssetRegistry::BuildEntry"))
            return(nullptr);

        if(!geometry_registry||!recipe_registry)
        {
            GLogError(u8"[PrimitiveAssetRegistry] 未绑定几何/配方注册器，无法装配图元资产");
            return(nullptr);
        }

        // 走 URI 门面：`geo:builtin:cube` / `builtin:cube` / `geo:file:...` / 裸路径
        // 全部在这里合流，规约层不需要知道自己写的是哪种来源。
        GeometryAsset *geometry_asset=geometry_registry->GetOrLoadURI(spec.geometry_path);

        if(!geometry_asset)
        {
            GLogError(u8"[PrimitiveAssetRegistry] 几何资产解析失败：%s",
                      reinterpret_cast<const char *>(ToU8String(spec.geometry_path).c_str()));
            return(nullptr);
        }

        const mtl::MaterialRecipe *surface_recipe=
            recipe_registry->FindByName(spec.recipe_name.c_str());

        if(!surface_recipe)
        {
            GLogError(u8"[PrimitiveAssetRegistry] 材质配方未找到：%s（图元 %s）",
                      spec.recipe_name.c_str(),
                      reinterpret_cast<const char *>(resource_id.c_str()));
            return(nullptr);
        }

        Entry *entry=new Entry;

        if(!entry)
            return(nullptr);

        entry->resource_id=resource_id;

        // 主变体(Surface)恒为第 0 条：`GetDefaultVariant()` / 运行期默认索引都依赖这一约定。
        entry->variants.Reserve(spec.extra_variants.GetCount()+1);
        PrimitiveVariant surface_variant{};

        surface_variant.material_recipe=surface_recipe;
        surface_variant.recipe_handle =recipe_registry->HandleOfRecipe(surface_recipe);
        surface_variant.purpose       =PrimitiveVariantPurpose::Surface;
        surface_variant.lod_index     =0;

        entry->variants.Add(surface_variant);

        for(PrimitiveVariantSpec *variant_spec:spec.extra_variants)
        {
            const mtl::MaterialRecipe *recipe=
                recipe_registry->FindByName(variant_spec->recipe_name.c_str());

            if(!recipe)
            {
                GLogError(u8"[PrimitiveAssetRegistry] 变体材质配方未找到：%s（图元 %s）",
                          variant_spec->recipe_name.c_str(),
                          reinterpret_cast<const char *>(resource_id.c_str()));

                delete entry;
                return(nullptr);
            }

            PrimitiveVariant variant{};

            variant.material_recipe=recipe;
            variant.recipe_handle =recipe_registry->HandleOfRecipe(recipe);
            variant.purpose       =variant_spec->purpose;
            variant.lod_index     =variant_spec->lod_index;

            entry->variants.Add(variant);
        }

        // 变体数组已定长：此后 asset 里存的是这份存储的裸指针，绝不能再 Add/Wait 扩容。
        entry->asset=PrimitiveAsset(geometry_asset->GetGeometry(),
                                    geometry_asset,
                                    entry->variants.GetData(),
                                    static_cast<uint32_t>(entry->variants.GetCount()),
                                    spec.primitive_type);

        // rh4-pc-3：几何的**权威身份**在此定格。依赖边登记的是句柄而不是裸指针 ——
        // 几何表换代/退休后旧句柄确定失配，边不会悄悄指向同址重建的新对象。
        entry->geometry_handle=geometry_registry->HandleOf(geometry_asset);

        // rh4-pc-4b：把权威几何身份携带进资产本体（值语义，拷贝/移动随传）。
        entry->asset.SetGeometryHandle(entry->geometry_handle);

        if(!entry->asset.IsDeclared())
        {
            GLogError(u8"[PrimitiveAssetRegistry] 装配出的图元资产非法：%s",
                      reinterpret_cast<const char *>(resource_id.c_str()));
            delete entry;
            return(nullptr);
        }

        if(!RegisterEntry(entry))
        {
            delete entry;
            return(nullptr);
        }

        return(entry);
    }

    PrimitiveAsset *PrimitiveAssetRegistry::GetOrLoad(const OSString &filename)
    {
        if(filename.IsEmpty())
        {
            GLogError(u8"[PrimitiveAssetRegistry] GetOrLoad 收到空文件名");
            return(nullptr);
        }

        U8String resource_id(u8"prmfile:");

        resource_id+=ToU8String(filename);

        if(Entry *found=FindEntry(resource_id))
            return(const_cast<PrimitiveAsset *>(&found->asset));

        PrimitiveAssetSpec spec;

        if(!LoadPrimitiveAssetSpecFromTOML(filename,spec))
            return(nullptr);

        const OSString base_dir=
            (hgl::filesystem::Path(filename).GetParent()).ToOSString();

        // 只有「路径来源」才按 TOML 目录解析相对路径；`builtin:` 是名字不是路径。
        // 重写走 target 段再拼回去，这样 `geo:file:x` / `file:x` 都不会把前缀
        // 卷进相对路径解析里。
        const asset::AssetURI geometry_uri=asset::AssetURI::Parse(spec.geometry_path);

        if(!geometry_uri.IsBuiltin())
        {
            spec.geometry_path=asset::AssetURI::MakeAssetURI(
                geometry_uri.type,
                geometry_uri.source,
                ResolveRelative(base_dir,geometry_uri.target));
        }

        Entry *entry=BuildEntry(spec,resource_id);

        return(entry?&entry->asset:nullptr);
    }

    PrimitiveAsset *PrimitiveAssetRegistry::GetOrCreate(const PrimitiveAssetSpec &spec)
    {
        if(!spec.IsValid())
        {
            GLogError(u8"[PrimitiveAssetRegistry] GetOrCreate 收到非法规约");
            return(nullptr);
        }

        U8String resource_id;

        if(!spec.name.IsEmpty())
        {
            resource_id=U8String(u8"prm:@");
            resource_id+=ToU8String(AnsiString(spec.name));
        }
        else
        {
            resource_id=U8String(u8"prmfile:");
            resource_id+=ToU8String(spec.geometry_path);
        }

        if(Entry *found=FindEntry(resource_id))
            return(const_cast<PrimitiveAsset *>(&found->asset));

        Entry *entry=BuildEntry(spec,resource_id);

        return(entry?&entry->asset:nullptr);
    }

    const PrimitiveAsset *PrimitiveAssetRegistry::GetAt(const int index)const
    {
        if(index<0||index>=entries.GetCount())
            return(nullptr);

        const Entry *entry=entries[index];

        return(entry?&entry->asset:nullptr);
    }

    const PrimitiveAsset *PrimitiveAssetRegistry::FindByUri(const U8String &resource_id)const
    {
        const Entry *entry=FindEntry(resource_id);

        return(entry?&entry->asset:nullptr);
    }

    bool PrimitiveAssetRegistry::RegisterEntry(Entry *entry)
    {
        if(!entry)
            return(false);

        // 容器容量先备齐：提交之后的入表不允许再分配。
        try
        {
            entries.Reserve(entries.GetCount()+1);
        }
        catch(...)
        {
            GLogError(u8"[PrimitiveAssetRegistry] 条目表扩容失败，条目未入表");
            return(false);
        }

        ResourceRegistryTransaction<PrimitiveAssetTag,PrimitiveAsset> tx;

        // rh4-pc-3：几何依赖边与图元身份在**同一次事务**里预留/提交。
        // 未绑定图、或几何从未入表（内联/测试资产，拿不到身份）⇒ 不登记边，
        // 行为与接入前一致；一旦要登记，边失败就是整条失败，不留半条目。
        ResourceDependencySpec geometry_spec;
        uint32_t dependency_count=0;

        if(dependency_graph&&entry->geometry_handle.IsValid())
        {
            geometry_spec.dependency=ResourceRef::Of(entry->geometry_handle);
            geometry_spec.reason    ="primitive.geometry";
            dependency_count        =1;
        }

        if(tx.PrepareUnnamed(slot_map,&entry->asset,
                             dependency_graph,&geometry_spec,dependency_count)!=RegistryPrepareResult::Ok)
        {
            GLogError(u8"[PrimitiveAssetRegistry] 图元身份预留失败，条目未入表");
            return(false);
        }

        const PrimitiveHandle handle=tx.Commit();

        if(!handle.IsValid())
        {
            GLogError(u8"[PrimitiveAssetRegistry] 图元身份提交被否决，条目未入表");
            return(false);
        }

        entry->handle=handle;

        entries.Add(entry);

        // 遥测（P4-4）
        GetResourceTelemetryLedger().Publish(this, slot_map, sizeof(PrimitiveAsset));
        return(true);
    }

    PrimitiveAssetRegistry::Entry *PrimitiveAssetRegistry::FindEntryByHandle(const PrimitiveHandle handle)const
    {
        if (!handle.IsValid())
            return nullptr;

        for (Entry *entry : entries)
            if (entry && entry->handle == handle)
                return entry;

        return nullptr;
    }

    void PrimitiveAssetRegistry::DetachEdge(Entry *entry)
    {
        if (!entry || !dependency_graph || !entry->handle.IsValid())
            return;

        // 只摘「本条目作为 dependent」的出边；同一身份可能有多条出边。
        dependency_graph->RemoveAllAsDependent(ResourceRef::Of(entry->handle));
    }

    void PrimitiveAssetRegistry::DestroyEntry(Entry *entry)
    {
        if (!entry)
            return;

        // 顺序不可换：摘边需要 dependent 身份，销毁之后就无从取回。
        DetachEdge(entry);

        entries.Remove(entry);      // 已摘过的（Clear 路径）是无操作

        delete entry;
    }

    void PrimitiveAssetRegistry::ReapDeferredEntries()
    {
        for (int i = deferred_entries_.GetCount() - 1; i >= 0; --i)
        {
            const DeferredEntry &deferred = deferred_entries_[i];

            // 借用未归还 ⇒ 仍不得销毁（槽表的推迟表/消费方可能还拿着内嵌成员）。
            if (slot_map.BorrowCountOf(deferred.handle) != 0)
                continue;

            DestroyEntry(deferred.entry);
            deferred_entries_.Delete(i, 1);
        }
    }

    bool PrimitiveAssetRegistry::SettleEntry(Entry *entry, const bool closing_all)
    {
        if (!entry)
            return true;

        const PrimitiveHandle handle = entry->handle;
        PrimitiveAsset *handed_back = nullptr;

        const HandleSlotMap::ReleaseResult result =
            handle.IsValid() ? slot_map.ReleaseSlot(handle, handed_back)
                             : HandleSlotMap::ReleaseResult::Failed;

        switch (result)
        {
            case HandleSlotMap::ReleaseResult::Released:
                // 身份失效且载荷已交还：不存在借用，销毁安全。
                // 载荷就是 `entry->asset`（内嵌成员），因此直接销毁本条目 ——
                // 不能再用身份反查（身份此刻已经不可解析）。
                DestroyEntry(entry);
                return true;

            case HandleSlotMap::ReleaseResult::DeferredUses:
                // 身份已失效、借用仍在：条目连同依赖边保活到借用归还。
                deferred_entries_.Add({entry, handle});
                return true;

            default:
                break;
        }

        if (!closing_all)
            return false;               // 单条退休：身份未变 ⇒ 责任保留，下轮重试

        // 整表关闭：随后会 `InvalidateAll()`，因此只要没有借用在身就可以销毁。
        if (!handle.IsValid() || slot_map.BorrowCountOf(handle) == 0)
        {
            DestroyEntry(entry);
            return true;
        }

        deferred_entries_.Add({entry, handle});
        return true;
    }

    uint32 PrimitiveAssetRegistry::PumpRetirement()
    {
        // 借用已归还的推迟条目先收敛（摘边 + 销毁）。
        ReapDeferredEntries();

        if (retire_requests_.GetCount() == 0)
            return 0;

        ValueArray<PrimitiveHandle> remaining;
        uint32 retired = 0;

        for (int i = 0; i < retire_requests_.GetCount(); ++i)
        {
            const PrimitiveHandle handle = retire_requests_[i];

            // 身份已失效且不在推迟表里 ⇒ 责任已经结清（例如整表关闭顺带处理）。
            if (!slot_map.IsAlive(handle))
                continue;

            // 还有消费者声明要长期持有 ⇒ 等最后一份归还；请求保留，下一轮重试。
            if (HasShares(handle))
            {
                remaining.Add(handle);
                continue;
            }

            Entry *entry = FindEntryByHandle(handle);

            if (!entry)
            {
                // 身份有效却找不到条目：责任无处可落（不应发生）。保留会永久滞留，
                // 丢弃则无副作用 —— 记一条错误并丢弃。
                GLogError(u8"[PrimitiveAssetRegistry] 退休请求找不到条目，丢弃：%u",
                          static_cast<uint32>(handle.Index()));
                continue;
            }

            if (SettleEntry(entry, false))
                ++retired;
            else
                remaining.Add(handle);
        }

        retire_requests_.Clear();

        for (int i = 0; i < remaining.GetCount(); ++i)
            retire_requests_.Add(remaining[i]);

        return retired;
    }

    void PrimitiveAssetRegistry::Clear()
    {
        // R2-C：退休位关闭时保留条目并记账（条目本身是 CPU 数据，但保留可以让
        // 「谁退休了什么」在各注册表之间口径一致，且报告能计入残留）。
        if(!RetireAllowed("PrimitiveAssetRegistry::Clear"))
            return;

        // 与单条退休同一口径逐条结算：借用中的条目必须连同依赖边一起保活，
        // 否则「先销毁、后归还」就是 use-after-free。
        // 倒序遍历：`DestroyEntry` 会从 `entries` 摘除，倒序保证未处理的元素不被换位。
        for (int i = entries.GetCount() - 1; i >= 0; --i)
        {
            Entry *const entry = entries[i];

            if (!entry)
            {
                entries.Delete(i, 1);
                continue;
            }

            // 整表关闭：先摘掉拥有型表里的引用，所有权交给结算结论。
            entries.Delete(i, 1);
            SettleEntry(entry, true);
        }

        retire_requests_.Clear();

        // 兜底：在途预留等不在 `entries` 里的槽位同样必须失效。
        slot_map.InvalidateAll();

        // 已归还借用的推迟条目在此收敛（先摘边、再销毁）。
        ReapDeferredEntries();
    }
}//namespace hgl::graph
