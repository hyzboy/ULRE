#include<hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include<hgl/core/ResourceTelemetryLedger.h>
#include<hgl/core/ResourceRegistryTransaction.h>
#include<hgl/scene/assets/PrimitiveAssetFile.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/scene/vulkan/assets/MaterialRecipeRegistry.h>
#include<hgl/filesystem/Path.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/utf.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::scene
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

        GeometryHandle ResolveRuntimeGeometryHandle(GeometryAssetRegistry *geometry_registry,
                                                    const scene::PrimitiveAsset &asset)
        {
            Geometry *geometry = asset.GetGeometry();

            if(!geometry_registry || !geometry)
                return GeometryHandle();

            const GeometryHandle declared = asset.GetGeometryHandle();

            if(declared.IsValid())
            {
                if(!geometry_registry->IsGeometryHandleAlive(declared))
                    return GeometryHandle();

                auto borrow = geometry_registry->BorrowGeometry(declared);
                if(!borrow || borrow->GetGeometry() != geometry)
                    return GeometryHandle();

                return declared;
            }

            for(GeometryAsset *candidate : geometry_registry->GetAssets())
            {
                if(candidate && candidate->GetGeometry() == geometry)
                    return geometry_registry->HandleOf(candidate);
            }

            return GeometryHandle();
        }

        const ::hgl::mtl::MaterialRecipe *ResolveVariantRecipe(
            const ::hgl::mtl::MaterialRecipeRegistry *recipe_registry,
            const scene::PrimitiveVariant &variant)
        {
            if(variant.material_recipe)
                return variant.material_recipe;

            if(recipe_registry && variant.recipe_handle.IsValid())
            {
                const ::hgl::mtl::MaterialRecipeAsset *resolved =
                    recipe_registry->Resolve(variant.recipe_handle);
                if(resolved)
                    return &resolved->GetRecipe();
            }

            return nullptr;
        }

        bool RuntimeVariantContentEquals(const scene::PrimitiveVariant &a,
                                         const scene::PrimitiveVariant &b,
                                         const ::hgl::mtl::MaterialRecipeRegistry *recipe_registry)
        {
            if(a.purpose != b.purpose || a.lod_index != b.lod_index)
                return false;

            const ::hgl::mtl::MaterialRecipe *recipe_a = ResolveVariantRecipe(recipe_registry, a);
            const ::hgl::mtl::MaterialRecipe *recipe_b = ResolveVariantRecipe(recipe_registry, b);

            if(!recipe_a || !recipe_b)
                return recipe_a == recipe_b && a.recipe_handle == b.recipe_handle;

            if(a.recipe_handle.IsValid() && b.recipe_handle.IsValid()
             && a.recipe_handle == b.recipe_handle)
                return true;

            return recipe_a->mesh_shader_mode == recipe_b->mesh_shader_mode
                && ::hgl::mtl::HashMaterialRecipe(*recipe_a)
                   == ::hgl::mtl::HashMaterialRecipe(*recipe_b);
        }
    }//namespace

    PrimitiveAssetRegistry::~PrimitiveAssetRegistry()
    {
        // 遥测：注销发布者，必须在槽表销毁前完成（账本登记的是槽表地址）。
        GetResourceTelemetryLedger().Unpublish(this);

        Clear();

        // 已归还借用的延迟条目收敛（先摘边、再销毁）。
        ReapDeferredEntries();

        // 仍有条目/延迟表残留 ⇒ 借用或份额没有在本域寿命内归还。fail-closed：
        // 不销毁（泄漏优于 UAF），如实记账后由域关闭路径作为违约残留上报。
        if (!entries.IsEmpty() || !deferred_entries_.IsEmpty())
        {
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 析构仍有残留：条目 {}、延迟 {} （借用/份额未归还，按违约保留，不提前销毁）",
                      entries.GetCount(), deferred_entries_.GetCount());
        }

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
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 未绑定几何/配方注册器，无法装配图元资产");
            return(nullptr);
        }

        // 走 URI 门面：`geo:builtin:cube` / `builtin:cube` / `geo:file:...` / 裸路径
        // 全部在这里合流，规约层不需要知道自己写的是哪种来源。
        GeometryAsset *geometry_asset=geometry_registry->GetOrLoadURI(spec.geometry_path);

        if(!geometry_asset)
        {
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 几何资产解析失败：{}",
                      reinterpret_cast<const char *>(ToU8String(spec.geometry_path).c_str()));
            return(nullptr);
        }

        const ::hgl::mtl::MaterialRecipe *surface_recipe=
            recipe_registry->FindByName(spec.recipe_name.c_str());

        if(!surface_recipe)
        {
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 材质配方未找到：{}（图元 {}）",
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
            const ::hgl::mtl::MaterialRecipe *recipe=
                recipe_registry->FindByName(variant_spec->recipe_name.c_str());

            if(!recipe)
            {
                MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 变体材质配方未找到：{}（图元 {}）",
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
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 装配出的图元资产非法：{}",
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
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] GetOrLoad 收到空文件名");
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
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] GetOrCreate 收到非法规约");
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

    PrimitiveHandle PrimitiveAssetRegistry::RegisterRuntimeAsset(const scene::PrimitiveAsset &asset,
                                                                 const U8String &resource_id)
    {
        if (!asset.IsValid() || resource_id.IsEmpty())
            return PrimitiveHandle();

        if (!geometry_registry || !recipe_registry)
        {
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 运行时图元需要已绑定的几何/配方注册器，拒绝不安全引用：{}",
                      reinterpret_cast<const char *>(resource_id.c_str()));
            return PrimitiveHandle();
        }

        const GeometryHandle geometry_handle =
            ResolveRuntimeGeometryHandle(geometry_registry, asset);

        if (!geometry_handle.IsValid())
        {
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 运行时图元几何不在托管注册表中，拒绝不安全引用：{}",
                      reinterpret_cast<const char *>(resource_id.c_str()));
            return PrimitiveHandle();
        }

        if (Entry *found = FindEntry(resource_id))
        {
            bool same = found->geometry_handle == geometry_handle
                     && found->asset.GetPrimitiveType() == asset.GetPrimitiveType()
                     && found->asset.GetMaterialIndex() == asset.GetMaterialIndex()
                     && found->asset.GetVariantCount() == asset.GetVariantCount();

            if (same)
            {
                for (uint32_t i = 0u; i < asset.GetVariantCount(); ++i)
                {
                    const scene::PrimitiveVariant *existing = found->asset.GetVariant(i);
                    const scene::PrimitiveVariant *incoming = asset.GetVariant(i);
                    if (!existing || !incoming
                     || !RuntimeVariantContentEquals(*existing, *incoming, recipe_registry))
                    {
                        same = false;
                        break;
                    }
                }
            }

            if (same)
                return found->handle;

            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 运行时图元 ID 冲突（同 ID 不同内容）：{}",
                      reinterpret_cast<const char *>(resource_id.c_str()));
            return PrimitiveHandle();
        }

        if (!AdmissionsAllowed("PrimitiveAssetRegistry::RegisterRuntimeAsset"))
            return PrimitiveHandle();

        Entry *entry = new Entry;
        if (!entry)
            return PrimitiveHandle();

        entry->resource_id = resource_id;
        entry->geometry_handle = geometry_handle;

        const uint32_t variant_count = asset.GetVariantCount();
        entry->variants.Reserve(static_cast<int>(variant_count));
        entry->owned_recipes.Reserve(static_cast<int>(variant_count));

        for (uint32_t i = 0u; i < variant_count; ++i)
        {
            const scene::PrimitiveVariant *source = asset.GetVariant(i);
            if (!source || !source->IsValid())
            {
                MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 运行时图元含非法变体：{}",
                          reinterpret_cast<const char *>(resource_id.c_str()));
                delete entry;
                return PrimitiveHandle();
            }

            scene::PrimitiveVariant variant = *source;

            if (variant.recipe_handle.IsValid())
            {
                const ::hgl::mtl::MaterialRecipeAsset *resolved =
                    recipe_registry->Resolve(variant.recipe_handle);
                if (!resolved)
                {
                    MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 运行时图元配方句柄失效：{}",
                              reinterpret_cast<const char *>(resource_id.c_str()));
                    delete entry;
                    return PrimitiveHandle();
                }
                variant.material_recipe = &resolved->GetRecipe();
            }
            else
            {
                const ::hgl::mtl::MaterialRecipe *inline_recipe = source->material_recipe;
                if (!inline_recipe)
                {
                    delete entry;
                    return PrimitiveHandle();
                }

                const MaterialRecipeHandle registered =
                    recipe_registry->HandleOfRecipe(inline_recipe);

                if (registered.IsValid())
                {
                    const ::hgl::mtl::MaterialRecipeAsset *resolved =
                        recipe_registry->Resolve(registered);
                    if (!resolved)
                    {
                        delete entry;
                        return PrimitiveHandle();
                    }
                    variant.material_recipe = &resolved->GetRecipe();
                    variant.recipe_handle = registered;
                }
                else
                {
                    const ::hgl::mtl::MaterialRecipe *owned =
                        entry->owned_recipes.Create(*inline_recipe);
                    if (!owned)
                    {
                        delete entry;
                        return PrimitiveHandle();
                    }
                    variant.material_recipe = owned;
                    variant.recipe_handle = MaterialRecipeHandle();
                }
            }

            entry->variants.Add(variant);
        }

        entry->asset = PrimitiveAsset(asset.GetGeometry(),
                                      entry->variants.GetData(),
                                      variant_count,
                                      asset.GetPrimitiveType());
        entry->asset.SetGeometryHandle(geometry_handle);
        entry->asset.SetMaterialIndex(asset.GetMaterialIndex());

        if (!entry->asset.IsDeclared())
        {
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 运行时图元装配非法：{}",
                      reinterpret_cast<const char *>(resource_id.c_str()));
            delete entry;
            return PrimitiveHandle();
        }

        if (!RegisterEntry(entry))
        {
            delete entry;
            return PrimitiveHandle();
        }
        return entry->handle;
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
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 条目表扩容失败，条目未入表");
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
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 图元身份预留失败，条目未入表");
            return(false);
        }

        const PrimitiveHandle handle=tx.Commit();

        if(!handle.IsValid())
        {
            MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 图元身份提交被否决，条目未入表");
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

    bool PrimitiveAssetRegistry::IsDeferred(const PrimitiveHandle handle) const noexcept
    {
        if (!handle.IsValid())
            return false;

        for (int i = 0; i < deferred_entries_.GetCount(); ++i)
            if (deferred_entries_[i].handle == handle)
                return true;

        return false;
    }

    uint32 PrimitiveAssetRegistry::ReapDeferredEntries()
    {
        uint32 destroyed = 0;

        for (int i = deferred_entries_.GetCount() - 1; i >= 0; --i)
        {
            const DeferredEntry deferred = deferred_entries_[i];

            if (!deferred.entry)
            {
                deferred_entries_.Delete(i, 1);
                continue;
            }

            // 判定类条目（正常路径不会出现）：身份已失效却仍有借用，任何借用
            // 计数都不可信。fail-closed —— 保活并计入残留，绝不猜一个「大概归零了」。
            if (deferred.identity_dead)
                continue;

            // 身份仍存活 ⇒ `BorrowCountOf` 是真实借用数，可据此等归零。
            if (deferred.handle.IsValid() && slot_map.IsAlive(deferred.handle)
             && slot_map.BorrowCountOf(deferred.handle) != 0)
                continue;

            // 先摘出延迟表：`SettleEntry` 对已登记条目幂等，留在表里会原样返回、
            // 永远收敛不了。
            deferred_entries_.Delete(i, 1);

            switch (SettleEntry(deferred.entry, true))
            {
                case SettleOutcome::Destroyed:
                    ++destroyed;
                    break;

                case SettleOutcome::Deferred:
                    // 判定与槽表再次不一致：责任已由 `SettleEntry` 放回延迟表。
                    break;

                default:
                    // 责任仍在本表（槽位释放失败）⇒ 放回延迟表，不能留在原地被覆盖。
                    if (deferred_entries_.Add(deferred) < 0)
                    {
                        MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 延迟条目归还登记失败，条目保活至析构：{}",
                                  static_cast<uint32>(deferred.handle.Index()));
                    }
                    break;
            }
        }

        // 清表时因借用/份额推迟的身份作废：只有条目与延迟表**都**空时才能作废
        // 剩余身份（含在途预留）。提前作废会让借用判活失真。
        if (invalidate_on_drain_ && entries.IsEmpty() && deferred_entries_.IsEmpty())
        {
            slot_map.InvalidateAll();
            invalidate_on_drain_ = false;
        }

        return destroyed;
    }

    PrimitiveAssetRegistry::SettleOutcome PrimitiveAssetRegistry::SettleEntry(Entry *entry,
                                                                              const bool closing_all)
    {
        if (!entry)
            return SettleOutcome::Destroyed;    // 无条目即无责任

        const PrimitiveHandle handle = entry->handle;

        // 已登记过 ⇒ 幂等（Pump / Clear / Reap 可能针对同一条重复调用）。
        if (IsDeferred(handle))
            return SettleOutcome::Deferred;

        // ① 仍有借用：身份此刻**仍存活**，登记延迟即可，绝不失效身份 ——
        //    失效之后 `BorrowCountOf` 恒为 0，收割会在借用还在时销毁条目。
        if (handle.IsValid() && slot_map.BorrowCountOf(handle) != 0)
        {
            if (deferred_entries_.Add({entry, handle, false}) < 0)
            {
                MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 借用期条目登记失败，退休责任保留：{}",
                          static_cast<uint32>(handle.Index()));
                return SettleOutcome::Retained;
            }

            return SettleOutcome::Deferred;
        }

        PrimitiveAsset *handed_back = nullptr;

        const HandleSlotMap::ReleaseResult result =
            handle.IsValid() ? slot_map.ReleaseSlot(handle, handed_back)
                             : HandleSlotMap::ReleaseResult::Failed;

        switch (result)
        {
            case HandleSlotMap::ReleaseResult::Released:
                // 身份失效且载荷已交还（载荷就是 `entry->asset`，不能再用身份反查）。
                DestroyEntry(entry);
                return SettleOutcome::Destroyed;

            case HandleSlotMap::ReleaseResult::DeferredUses:
                // 判据说没借用、槽表却说有：两边不一致。fail-closed 保活并记残留，
                // 不猜、不摘边、不销毁（泄漏优于 UAF）。
                MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 借用判据与槽表不一致，条目保活并记残留：{}",
                          static_cast<uint32>(handle.Index()));
                if (deferred_entries_.Add({entry, handle, true}) < 0)
                    return SettleOutcome::Retained;
                return SettleOutcome::Deferred;

            default:
                break;
        }

        if (!closing_all)
            return SettleOutcome::Retained;     // 单条退休：身份未变 ⇒ 下轮重试

        // 整表关闭：身份仍可解析说明 `ReleaseSlot` 只是预留失败，载荷还挂在槽位上
        // ⇒ 不得销毁（否则槽位留下悬空载荷）。只有身份已不可解析才可销毁。
        if (handle.IsValid() && slot_map.IsAlive(handle))
            return SettleOutcome::Retained;

        DestroyEntry(entry);
        return SettleOutcome::Destroyed;
    }

    uint32 PrimitiveAssetRegistry::PumpRetirement()
    {
        // R3-b：帧边界/关闭泵是拥有者线程的**唯一**常规收敛点。
        //   ① 先排空跨线程归还（否则 HasAny/LiveShareCount 会一直保守报"有份额"，
        //      关闭永远等不到归零）；
        //   ② 再清掉已失效身份的待交接占位（否则占位计入容量，长期运行后
        //      新份额发行会因容量耗尽被拒）。
        if (holders_)
        {
            holders_->DrainOrphans();
            holders_->ReapStalePendingReturns();
        }

        // 借用已归还的延迟条目先收敛（摘边 + 销毁）。
        uint32 retired = ReapDeferredEntries();

        const int count = retire_requests_.GetCount();
        if (count == 0)
            return retired;

        int write = 0;

        // 原地压缩：`write <= i`，覆盖已处理位置不会丢未读元素；也不再需要
        // 临时数组（此前回填失败会丢掉已受理的退休责任）。
        for (int i = 0; i < count; ++i)
        {
            const PrimitiveHandle handle = retire_requests_[i];

            // 身份已失效 ⇒ 责任已经结清（例如关闭路径顺带处理）。
            if (!slot_map.IsAlive(handle))
                continue;

            // 责任已移交延迟表：准入仍由 `IsClosing` 保持关闭。
            if (IsDeferred(handle))
                continue;

            // 还有消费者声明要长期持有 ⇒ 等最后一份归还；请求保留，下一轮重试。
            if (HasShares(handle))
            {
                retire_requests_[write++] = handle;
                continue;
            }

            Entry *entry = FindEntryByHandle(handle);

            if (!entry)
            {
                // 身份有效却找不到条目：责任无处可落。丢弃会变成「静默吞掉已受理
                // 的退休」，因此保留请求并计入阻塞，由关闭报告如实暴露。
                MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 退休请求找不到条目，保留待查：{}",
                          static_cast<uint32>(handle.Index()));
                retire_requests_[write++] = handle;
                continue;
            }

            switch (SettleEntry(entry, false))
            {
                case SettleOutcome::Destroyed:
                    ++retired;
                    break;

                case SettleOutcome::Deferred:
                    // 责任已由延迟表承接，请求不必再留。
                    break;

                default:
                    retire_requests_[write++] = handle;
                    break;
            }
        }

        if (write < count)
            retire_requests_.Delete(write, count - write);

        // 本轮结清后可能刚好满足「清表待作废身份」的条件，再收敛一次。
        retired += ReapDeferredEntries();

        return retired;
    }

    void PrimitiveAssetRegistry::Clear()
    {
        // R2-C：退休位关闭时保留条目并记账（条目本身是 CPU 数据，但保留可以让
        // 「谁退休了什么」在各注册表之间口径一致，且报告能计入残留）。
        if(!RetireAllowed("PrimitiveAssetRegistry::Clear"))
            return;

        // 与单条退休同一口径逐条结算：有借用 ⇒ 保留身份并登记延迟；
        // 有份额 ⇒ 保留条目与责任。两者都不允许静默销毁。
        // 倒序遍历：`DestroyEntry` 会从 `entries` 摘除，倒序保证未处理元素不被换位。
        for (int i = entries.GetCount() - 1; i >= 0; --i)
        {
            Entry *const entry = entries[i];

            if (!entry)
            {
                entries.Delete(i, 1);
                continue;
            }

            // 别的世界还在用 ⇒ 不得静默抹掉；条目留在表里，由 Pump 在份额归还后收敛。
            if (HasShares(entry->handle))
                continue;

            SettleEntry(entry, true);   // 成功则已从 entries 摘除；失败则原样保留
        }

        // 重建待退休簿：仍留在表里的条目必须保持「已受理」身份（拒新份额/新借用），
        // 否则它们会退化成没人推进的活条目。
        retire_requests_.Clear();

        for (int i = 0; i < entries.GetCount(); ++i)
        {
            Entry *const entry = entries[i];

            if (!entry || !entry->handle.IsValid() || IsDeferred(entry->handle))
                continue;

            if (retire_requests_.Add(entry->handle) < 0)
            {
                MLogErrorF(SceneAsset,"[PrimitiveAssetRegistry] 清表后待退休登记失败，责任保留：{}",
                          static_cast<uint32>(entry->handle.Index()));
            }
        }

        // 身份作废只能在条目与借用全部结清之后：提前 `InvalidateAll()` 会让
        // `BorrowCountOf` 恒为 0 —— 那正是此前「借用还在就销毁条目」的根因。
        if (entries.IsEmpty() && deferred_entries_.IsEmpty())
        {
            slot_map.InvalidateAll();
            invalidate_on_drain_ = false;
        }
        else
            invalidate_on_drain_ = true;

        // 已归还借用的条目在此收敛（先摘边、再销毁）。
        ReapDeferredEntries();
    }
}//namespace hgl::scene
