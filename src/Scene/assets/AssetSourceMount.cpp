#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/assets/PackSummaryRegistry.h>

#include<hgl/asset/AssetRelativePath.h>
#include<hgl/asset/AssetSource.h>
#include<hgl/asset/AssetStream.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/serialize/TomlCodec.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/Smart.h>
#include<hgl/type/StringList.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/utf.h>

DEFINE_LOGGER_MODULE(AssetMount)
USE_MODULE_LOGGER(AssetMount)

namespace hgl::scene
{
    using namespace hgl;

    namespace
    {
        /// 引擎侧保留的挂载根表。
        ///
        /// `AssetSource` 只提供「包裹内路径 → 包裹内路径」的解析，不暴露挂载根；
        /// 而异步读盘（`LoadedFileManager::Submit`）只吃**物理路径**。这里在挂载
        /// 成功时记下根，就能把 `pack(res):x/y` 换成真实磁盘路径，避免为了拿到
        /// 一个路径把整包同步读进内存。
        UnorderedMap<AnsiString, OSString> mount_roots;

        const OSString *FindMountRoot(const AnsiString &name)
        {
            return mount_roots.GetValuePointerByKey(name);
        }

        void SetMountRoot(const AnsiString &name,const OSString &root)
        {
            if(!mount_roots.Add(name,root))
                mount_roots.GetValueRefByKey(name)=root;
        }

        void RemoveMountRoot(const AnsiString &name)
        {
            mount_roots.DeleteByKey(name);
        }
    }//anonymous namespace

    bool MountAssetSource(const AssetSourceMountConfig &config,AnsiString *out_error)
    {
        if(out_error)
            out_error->Clear();

        if(config.name.IsEmpty()||config.root.IsEmpty())
        {
            if(out_error)
                *out_error="mount: empty name or root";
            return false;
        }

        // 幂等：同名已经挂上就直接成功。GraphicsContext 会在每个设备初始化时
        // 调一次本函数，而挂载表是进程级的 —— 重复挂载必须是无害的。
        if(asset::GetSource(config.name))
        {
            FLogInfoF("包裹 <{}> 已挂载，跳过",config.name.c_str());
            return true;
        }

        if(!filesystem::IsDirectory(config.root))
        {
            if(out_error)
                *out_error="mount: root is not a directory";
            FLogWarning(OS_TEXT("包裹 <")+ToOSString(config.name.c_str())+OS_TEXT("> 的根目录不存在：")+config.root);
            return false;
        }

        asset::AssetsSourceMountOptions options;

        options.build_index   = config.build_index;
        options.load_manifest = config.load_manifest;
        options.save_manifest = config.save_manifest;

        asset::AssetSource *src=asset::CreateSourceByFilesystem(config.name,config.root,
                                                               config.only_read,options);

        if(!src)
        {
            if(out_error)
                *out_error="mount: CreateSourceByFilesystem failed";
            FLogError(OS_TEXT("包裹 <")+ToOSString(config.name.c_str())+OS_TEXT("> 挂载失败：")+config.root);
            return false;
        }

        const asset::AssetIndexTable *index=src->GetIndexTable();
        const int indexed_count=(index?index->GetCount():0);

        // 注意：root 是 `OSString`（Windows 下为 UTF-16），不能用 u8 格式串的 `%s` 打印，
        // 否则只会输出首字符。这里统一走 OSString 拼接。
        FLogInfo(OS_TEXT("包裹 <")+ToOSString(config.name.c_str())+OS_TEXT("> 已挂载：root=")
                 +config.root+OS_TEXT(" 索引项=")+OSString::numberOf(indexed_count));

        SetMountRoot(config.name,config.root);

        if(index==nullptr)
        {
            FLogWarningF("包裹 <{}> 未建索引，只能按物理路径取流",config.name.c_str());
        }
        else if(config.build_index)
        {
            LoadPackSummaryForMount(config.name,config.root);
        }

        return true;
    }

    bool MountDefaultAssetSources(AnsiString *out_error)
    {
        AssetSourceMountConfig config;

        config.name = DEFAULT_ASSET_SOURCE_NAME;
        config.root = DEFAULT_ASSET_SOURCE_ROOT;

        // 早期示例仍走裸物理路径，缺 `res/` 不算致命错误。
        if(!filesystem::IsDirectory(config.root))
        {
            if(out_error)
                out_error->Clear();
            FLogNoticeF("未发现 res/ 目录，跳过默认包裹挂载");
            return false;
        }

        return MountAssetSource(config,out_error);
    }

    bool MountAssetSourcesFromToml(const OSString &path,AnsiString *out_error)
    {
        if(out_error)
            out_error->Clear();

        // ── 读入配置文件全文 ────────────────────────────────────────────────
        io::OpenFileInputStream opener(path);

        if(!opener)
        {
            if(out_error)
                *out_error="mount toml: cannot open file";
            FLogWarning(OS_TEXT("无法打开资产挂载配置文件：")+path);
            return false;
        }

        const int64 size=opener->GetSize();

        if(size<=0||size>INT_MAX)
        {
            if(out_error)
                *out_error="mount toml: file is empty or too large";
            FLogWarning(OS_TEXT("资产挂载配置文件内容为空或过大：")+path);
            return false;
        }

        AutoDeleteArray<char> buffer;

        if(!buffer.alloc(static_cast<size_t>(size)+1))
        {
            if(out_error)
                *out_error="mount toml: out of memory";
            return false;
        }

        if(opener->Read(buffer.data(),size)!=size)
        {
            if(out_error)
                *out_error="mount toml: read failed";
            return false;
        }

        buffer[static_cast<size_t>(size)]=0;

        // ── TOML → 值树（toml11 封在 CMAssetsManage 内，这里只摸 Value）────
        serialize::Value root;
        serialize::TomlParseError parse_error;

        if(!serialize::FromTomlText(buffer.data(),static_cast<size_t>(size),root,&parse_error))
        {
            const AnsiString detail=parse_error.Format();

            if(out_error)
                *out_error="mount toml: parse failed: "+detail;
            FLogError(OS_TEXT("资产挂载配置文件解析失败（")+ToOSString(detail.c_str())
                      +OS_TEXT("）：")+path);
            return false;
        }

        const serialize::Value *mounts=root.FindFieldExact("mount");

        if(!mounts||!mounts->IsArray())
        {
            if(out_error)
                *out_error="mount toml: no [[mount]] array";
            FLogWarning(OS_TEXT("资产挂载配置文件缺少 [[mount]] 数组：")+path);
            return false;
        }

        // ── 逐条挂载：单条失败只记录，不中断其余条目 ────────────────────────
        const int count=mounts->GetElementCount();
        int mounted_count=0;
        AnsiString first_error;

        for(int i=0;i<count;i++)
        {
            const serialize::Value *item=mounts->GetElement(i);

            if(!item||!item->IsTable())
                continue;

            const serialize::Value *name_v =item->FindFieldExact("name");
            const serialize::Value *root_v =item->FindFieldExact("root");

            if(!name_v||!name_v->IsString()||!root_v||!root_v->IsString())
            {
                FLogWarningF("资产挂载配置第 {} 条缺少 name/root 字符串字段，跳过",i+1);
                continue;
            }

            AssetSourceMountConfig config;

            const U8String &name_u8=name_v->GetString();
            const U8String &root_u8=root_v->GetString();

            config.name=AnsiString(reinterpret_cast<const char *>(name_u8.c_str()),
                                   static_cast<int>(name_u8.Length()));
            config.root=ToOSString(root_u8);

            bool flag;
            const serialize::Value *v=item->FindFieldExact("build_index");
            if(v&&v->GetBool(flag))
                config.build_index=flag;
            v=item->FindFieldExact("load_manifest");
            if(v&&v->GetBool(flag))
                config.load_manifest=flag;
            v=item->FindFieldExact("save_manifest");
            if(v&&v->GetBool(flag))
                config.save_manifest=flag;
            // only_read 过去被这里静默忽略：配置写了也不生效，离线工具写出的
            // 只读挂载在引擎侧仍按可写登记。补上解析，语义与 struct 默认值一致。
            v=item->FindFieldExact("only_read");
            if(v&&v->GetBool(flag))
                config.only_read=flag;

            AnsiString item_error;

            if(MountAssetSource(config,&item_error))
                ++mounted_count;
            else if(first_error.IsEmpty()&&!item_error.IsEmpty())
                first_error=item_error;
        }

        if(mounted_count==0)
        {
            if(out_error&&!first_error.IsEmpty())
                *out_error=first_error;
            return false;
        }

        FLogInfo(OS_TEXT("从配置文件挂载了 ")+OSString::numberOf(mounted_count)
                 +OS_TEXT(" 个资产包裹：")+path);

        return true;
    }

    void UnmountAssetSource(const AnsiString &name)
    {
        if(asset::UnregisterAssetsSource(name))
            FLogInfoF("包裹 <{}> 已注销",name.c_str());

        RemoveMountRoot(name);
        UnloadPackSummaryForMount(name);
    }

    void UnmountDefaultAssetSources()
    {
        UnmountAssetSource(DEFAULT_ASSET_SOURCE_NAME);
    }

    void UnmountAllAssetSources()
    {
        // UnmountAssetSource 会 DeleteByKey，边遍历边删会让迭代器失效 ⇒ 先快照键名。
        // （变量不叫 names：会撞 hgl::names() 自由函数，`names[i]` 被解析成调用。）
        AnsiStringList mount_names;

        for(const auto &pair : mount_roots)
            mount_names.Add(pair.first);

        for(int i=0;i<mount_names.GetCount();i++)
            UnmountAssetSource(mount_names[i]);

        ClearPackSummaries();
    }

    bool ResolveAssetPhysicalPath(const OSString &uri_text,asset::AssetType default_type,OSString &out_path)
    {
        out_path.Clear();

        const asset::AssetURI uri=asset::AssetURI::Parse(uri_text,default_type);

        if(uri.IsMounted())
        {
            // 挂载根优先查本层挂载表；查不到再向目录型后端要物理根
            // （Android 的 ext / data 段只有后者）。拿不到根说明这一段没挂上，
            // 或是容器型来源（apk 没有磁盘目录可言）—— 此时必须明确失败，
            // 静默退回「按原文当路径」只会把错误拖到后面变成「文件打不开」。
            OSString root;

            if(!GetAssetMountRoot(uri.pack_name,root))
            {
                MLogErrorF(SceneAsset,"[AssetSourceMount] 挂载段无法定位物理根目录（未挂载或容器型）: {}",
                          uri.pack_name.c_str());
                return false;
            }

            // 先试索引反查：`id:<32 hex>` 与「不带格式后缀的逻辑路径」在磁盘上
            // 根本没有对应文件名，直接拼路径必然失败。索引里记着真正的包内相对
            // 路径（含扩展名），并且已经裁决过 `.toml` / `.fb` 同名撞车该用哪个 ——
            // 这条通道同时也是「异步读盘不要为了拿一个路径把整包读进内存」的关键。
            asset::AssetSource *src=asset::GetSource(uri.pack_name);

            // 身份寻址与路径寻址是两条互不回落的分流：身份目标不是挂载内相对路径，
            // 必须先在索引里反查出物理相对路径，再交给目录型后端拼根。
            if(uri.IsIDTarget())
            {
                asset::AssetID id;

                if(!src||!src->HasIndexTable()||!uri.GetIDTarget(id))
                    return false;

                U8String pack_path;
                if(!src->ResolvePath(id,pack_path)||pack_path.IsEmpty())
                    return false;

                asset::AssetRelativePath resolved_path;
                if(!resolved_path.Assign(pack_path))
                    return false;

                out_path=filesystem::JoinPathWithFilename(root,resolved_path.ToOSString());

                if(filesystem::FileExist(out_path))
                    return true;

                out_path.Clear();
                return false;
            }

            // 非身份目标在挂载内一律按逻辑相对路径解析：统一分隔符/点段，
            // 并在这里拒绝绝对路径、盘符与 `..` 越界（旧写法直接把 target 拼到根上）。
            asset::AssetRelativePath relative_target;

            if(!uri.GetMountedRelativePath(relative_target))
            {
                MLogErrorF(SceneAsset,"[AssetSourceMount] 包裹内逻辑路径非法: pack={}",
                          uri.pack_name.c_str());
                return false;
            }

            if(src!=nullptr&&src->HasIndexTable()&&uri.HasType())
            {
                U8String pack_path;

                if(src->ResolvePath(uri.type,relative_target.ToU8String(),pack_path)
                 &&!pack_path.IsEmpty())
                {
                    asset::AssetRelativePath resolved_path;

                    if(resolved_path.Assign(pack_path))
                    {
                        out_path=filesystem::JoinPathWithFilename(root,resolved_path.ToOSString());

                        if(filesystem::FileExist(out_path))
                            return true;

                        out_path.Clear();
                    }
                }
            }

            // 原始素材（类型段就是物理后缀，索引里没有它的条目）才走直通拼接；
            // 拼进去的已是经过 AssetRelativePath 校验与归一化的路径。
            out_path=filesystem::JoinPathWithFilename(root,relative_target.ToOSString());

            if(filesystem::FileExist(out_path))
                return true;

            out_path.Clear();
            return false;
        }

        // `builtin` / `rt` / 无名 `pack` 没有磁盘对应物。
        if(uri.HasSource())
            return false;

        // 裸路径或 `file:`：定位段就是物理路径。盘符形态（`C:\a\b`）会被解析器
        // 把盘符当类型段，此时 `target` 已不是原文，直接按原文当路径试。
        out_path=(uri.target==uri_text)?uri.target:uri_text;

        if(filesystem::FileExist(out_path))
            return true;

        out_path.Clear();
        return false;
    }

    io::InputStream *OpenAssetInputStream(const asset::AssetURI &uri,AnsiString *out_error)
    {
        return asset::OpenAssetStream(uri,out_error);
    }

    io::InputStream *OpenAssetInputStream(const OSString &uri_text,
                                          asset::AssetType default_type,
                                          AnsiString *out_error)
    {
        const asset::AssetURI uri=asset::AssetURI::Parse(uri_text,default_type);

        // 盘符路径（`C:\a\b.scene`）会被 URI 解析器把 `C` 当成类型段、把 `\a\b.scene`
        // 当成定位段。来源仍是 Unknown 且定位段已不是原文 ⇒ 这不是 URI，按裸路径开。
        if(uri.source==asset::AssetSourceKind::Unknown&&!(uri.target==uri_text))
        {
            io::FileInputStream *fis=new io::FileInputStream;

            if(fis->Open(uri_text))
                return fis;

            delete fis;

            if(out_error)
                *out_error="cannot open file";
            return nullptr;
        }

        return asset::OpenAssetStream(uri,out_error);
    }

    asset::AssetSource *GetMountedAssetSource(const char *name)
    {
        if(name==nullptr||*name==0)
            name=DEFAULT_ASSET_SOURCE_NAME;

        return asset::GetSource(AnsiString(name));
    }

    int ListMountedAssetSourceNames(ManagedArray<AnsiString> &out_names)
    {
        int added = 0;

        for (auto &item : mount_roots)
        {
            // `ManagedArray` 拥有元素指针 ⇒ 放副本，不能放 `mount_roots` 里的借用。
            out_names.Create(item.first);
            ++added;
        }

        // 平台保留段（Android 的 apk / ext / data）由资源层自己登记，不写进挂载表；
        // 对上层来说它们同样是「可用的挂载名」，列目录、报表、GUI 都得看得见。
        ManagedArray<AnsiString> registered;
        if (asset::GetAssetsSourceNames(registered) > 0)
        {
            for (int i = 0; i < registered.GetCount(); ++i)
            {
                bool known = false;

                for (int j = 0; j < out_names.GetCount(); ++j)
                {
                    if (*out_names[j] == *registered[i])
                    {
                        known = true;
                        break;
                    }
                }

                if (!known)
                {
                    out_names.Create(*registered[i]);
                    ++added;
                }
            }
        }

        return added;
    }

    bool GetAssetMountRoot(const AnsiString &name,OSString &out_root)
    {
        out_root.Clear();

        const OSString *root=FindMountRoot(name);

        if(root)
        {
            out_root=*root;
            return true;
        }

        // 挂载名与 URI 里的拼写可能只差大小写（Windows 上尤其常见）。
        // 挂载表很小，精确查不到再折叠一次大小写。
        AnsiString lowered=name;
        lowered.LowerCase();

        for(const auto &pair : mount_roots)
        {
            AnsiString key=pair.first;
            key.LowerCase();

            if(key==lowered)
            {
                out_root=pair.second;
                return true;
            }
        }

        // 平台保留段（Android 的 `ext` / `data`）不经 asset_mount.toml，挂载表里没有
        // 它们的根记录，但后端本身就是目录型 ⇒ 直接向来源要物理根。
        // `apk` 段是容器（AAssetManager 里的 assets/），拿不到目录 ⇒ 返回 false，
        // 调用方因此不会把 URI 当磁盘路径拼出误导性的「文件打不开」。
        if (auto *src = asset::GetSource(name))
        {
            if (src->GetPhysicalRoot(out_root))
                return true;

            out_root.Clear();
        }

        return false;
    }

    int ListAssetDirectory(const AnsiString &dir_path,ManagedArray<asset::SourceEntry> &out,
                           const char *source_name)
    {
        asset::AssetSource *src=GetMountedAssetSource(source_name);

        if(src==nullptr)
            return -1;

        // `u8char` 在开 `HGL_SUPPORT_CHAR8_T` 时是 `char8_t`，与 `char` 不是同一类型，
        // 没有隐式转换。字节内容本来相同，直接重解释。
        const U8String u8_dir(reinterpret_cast<const u8char *>(dir_path.c_str()),dir_path.Length());

        return src->ListDirectory(u8_dir,out);
    }
}
