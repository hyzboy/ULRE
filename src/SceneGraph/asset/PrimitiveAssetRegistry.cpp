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

    void PrimitiveAssetRegistry::Clear()
    {
        // R2-C：退休位关闭时保留条目并记账（条目本身是 CPU 数据，但保留可以让
        // 「谁退休了什么」在各注册表之间口径一致，且报告能计入残留）。
        if(!RetireAllowed("PrimitiveAssetRegistry::Clear"))
            return;

        // rh4-pc-3：先摘出边，再让身份失效并销毁。不摘的话，几何侧的卸载准入会
        // 永远普查到一批早已不存在的图元依赖者 ⇒ 几何再也卸载不掉。
        // 按 dependent 身份整批摘除（而不是逐条 Remove）：一条条目可能不止一条出边。
        if(dependency_graph)
        {
            for(Entry *entry:entries)
            {
                if(entry&&entry->handle.IsValid())
                    dependency_graph->RemoveAllAsDependent(ResourceRef::Of(entry->handle));
            }
        }

        // 先让全部句柄失效，再销毁：反过来的话，delete 与消费者一次 Resolve 之间
        // 会留下「句柄仍有效、对象已没了」的窗口。
        slot_map.InvalidateAll();

        for(Entry *entry:entries)
            delete entry;

        entries.Clear();
    }
}//namespace hgl::graph
