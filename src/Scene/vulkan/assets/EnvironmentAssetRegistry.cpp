#include <hgl/scene/vulkan/assets/EnvironmentAssetRegistry.h>
#include <hgl/core/AssetDomainFacade.h>

#include <hgl/asset/AssetURI.h>
#include <hgl/asset/generated/EnvironmentSerialize.gen.h>
#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Path.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/serialize/ArchiveFile.h>
#include <hgl/type/ValueArray.h>
#include <hgl/utf.h>

#include <climits>



namespace hgl::scene
{
    namespace
    {
        /// `sh9.bands` 的基函数个数（Z-up L2，见 `EnvironmentSH9BandSpec`）
        constexpr int kSH9BandCount = 9;

        /// 支持的 `schema` 版本区间（1 = 旧单技术形态，2 = 统一多技术形态）
        constexpr uint32 kEnvironmentSchemaMinVersion = 1;
        constexpr uint32 kEnvironmentSchemaMaxVersion = 2;

        bool IsEnvironmentFlatFile(const OSString &name)
        {
            return name.EndsWith(OS_TEXT(".env.fb"))
                || name.EndsWith(OS_TEXT(".env"));
        }

        bool IsEnvironmentTomlFile(const OSString &name)
        {
            return name.EndsWith(OS_TEXT(".env.toml"))
                || name.EndsWith(OS_TEXT(".environment.toml"));
        }

        bool IsEnvironmentFile(const OSString &name)
        {
            return IsEnvironmentFlatFile(name) || IsEnvironmentTomlFile(name);
        }
    }//namespace

    EnvironmentAssetRegistry::EnvironmentAssetRegistry()
    {
        // 独立注册域：同类型的两张表（或表销毁后重建）必须得到不同身份，
        // 否则跨表旧身份会静默命中新表的对象。
        slot_map.BindDomain(
            GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Environment)));

        // fix-asset-object-shells：活信标（析构第一件事注销）。
        AssetDomainFacade::Get().Register(slot_map.GetDomain(), this);

        // 身份级退休需要准入权威。图恒无跨资源边，绑定失败必须如实记录：
        // 没有权威就不允许受理单资产退休（fail-closed）。
        retire_book_bound_ = retire_book_.Bind(identity_graph_);

        if (!retire_book_bound_)
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] 退休簿依赖图寿命信标绑定失败：单资产退休受理将 fail-closed（Clear()/关闭路径不受影响）");
    }

    EnvironmentAssetRegistry::~EnvironmentAssetRegistry()
    {
        // 先注销活信标：外壳从这一刻起确定解析失败，绝不接触正在析构的本表。
        AssetDomainFacade::Get().Unregister(slot_map.GetDomain(), this);

        // 遥测：注销发布者，必须在槽表销毁前完成（账本登记的是槽表地址）。
        GetResourceTelemetryLedger().Unpublish(this);

        // 身份必须确定解析失败，否则消费者会读到已释放槽位。
        slot_map.CloseDomain();
    }

    bool EnvironmentAssetRegistry::Validate(const EnvironmentSpec &spec, AnsiString &out_error) const
    {
        if (spec.schema < kEnvironmentSchemaMinVersion || spec.schema > kEnvironmentSchemaMaxVersion)
        {
            out_error  = "environment schema: 支持 ";
            out_error += AnsiString::numberOf(kEnvironmentSchemaMinVersion);
            out_error += "-";
            out_error += AnsiString::numberOf(kEnvironmentSchemaMaxVersion);
            out_error += "，实际 ";
            out_error += AnsiString::numberOf(spec.schema);
            return false;
        }

        const auto &bands = spec.sh9.bands;

        if (!bands.present)
            return true;

        // 显式系数只在 `auto_generate == false` 时被使用；此时条数必须齐。
        // `auto_generate` 为真还写了 bands 属于作者意图冲突 ⇒ 告警（按 auto 走）。
        if (!bands.value.GetCount())
            return true;        // 空数组等价于没写

        if (bands.value.GetCount() != kSH9BandCount)
        {
            out_error  = "sh9.bands: 必须正好 ";
            out_error += AnsiString::numberOf(kSH9BandCount);
            out_error += " 条，实际 ";
            out_error += AnsiString::numberOf(static_cast<int>(bands.value.GetCount()));
            return false;
        }

        const bool auto_generate = !spec.sh9.auto_generate.present || spec.sh9.auto_generate.value;
        if (auto_generate)
            MLogWarningF(SceneAsset,"[EnvironmentAssetRegistry] {} 同时写了 sh9.auto_generate=true 与 sh9.bands（{} 条），bands 会被忽略",
                        spec.name.IsEmpty() ? "<unnamed>" : spec.name.c_str(),
                        static_cast<int>(bands.value.GetCount()));

        return true;
    }

    EnvironmentAsset *EnvironmentAssetRegistry::Attach(EnvironmentSpec &&spec, const os_char *label)
    {
        // schema 1 → 2 归一化：把旧 [visual]/[ibl]/[ldr] 镜像进 [base]/默认技术段
        // （只填不清，旧字段原样保留；schema 2 手写键优先，幂等）
        NormalizeEnvironmentSpec(spec);

        EnvironmentAsset *asset = assets.Create(std::move(spec));

        if (!asset)
        {
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] 无法分配环境资产记录: {}",
                      label ? label : OS_TEXT("<memory>"));
            return nullptr;
        }

        asset->SetSource(label);

        // 代际身份（c52）：两阶段登记，身份预留 + 提交全部成功才算入表。
        // 失败时把刚建的记录摘掉，绝不留下「表里有记录、身份没发」的半登记。
        {
            ResourceRegistryTransaction<EnvironmentTag, EnvironmentAsset> tx;

            if (tx.PrepareUnnamed(slot_map, asset) != RegistryPrepareResult::Ok
                || !tx.Commit().IsValid())
            {
                MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] 环境身份登记失败，记录已摘除: source={}",
                          label ? label : OS_TEXT("<memory>"));

                EnvironmentAsset *detached = asset;
                assets.DetachElementByPointer(detached);
                delete detached;
                return nullptr;
            }

            GetResourceTelemetryLedger().Publish(this, slot_map, sizeof(EnvironmentAsset));
        }

        // 重名只告警不拒绝：身份首先由 URI / 路径决定，重名不会串数据，
        // 但会让 `env:@Name` 只命中第一个 —— 作者该知道这件事。
        if (!asset->GetEnvironmentName().IsEmpty()
         && FindByName(asset->GetEnvironmentName().c_str()) != asset)
            MLogWarningF(SceneAsset,"[EnvironmentAssetRegistry] 环境重名（先注册者优先）: {} source={}",
                        asset->GetEnvironmentName().c_str(),
                        label ? label : OS_TEXT("<memory>"));

        return asset;
    }

    EnvironmentAsset *EnvironmentAssetRegistry::RegisterFromToml(const os_char *label,
                                                                 const char  *content,
                                                                 const int    size)
    {
        last_error.Clear();

        if (!content || size <= 0)
        {
            last_error = "environment toml: 内容为空";
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}", last_error.c_str());
            return nullptr;
        }

        EnvironmentAsset temp_asset;
        AnsiString reason;
        if (!hgl::serialize::LoadAssetObjectFromText(temp_asset, content,
                                                     static_cast<size_t>(size), &reason))
        {
            last_error = "environment toml: 解析失败: ";
            last_error += reason;
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] 环境配置解析失败: {} ({})",
                      label ? label : OS_TEXT("<memory>"), last_error.c_str());
            return nullptr;
        }

        if (!Validate(temp_asset.GetSpec(), last_error))
        {
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] 环境配置校验失败: {} ({})",
                      label ? label : OS_TEXT("<memory>"), last_error.c_str());
            return nullptr;
        }

        EnvironmentAsset *asset = Attach(std::move(const_cast<EnvironmentSpec&>(temp_asset.GetSpec())), label);

        if (asset)
        {
            const char *env_name = asset->GetEnvironmentName().IsEmpty()
                                 ? "<unnamed>" : asset->GetEnvironmentName().c_str();
            const char *mode_name = hgl::asset::generated::AssetEnumName_SkyMode(
                                        asset->GetSpec().ambient.mode.present
                                            ? asset->GetSpec().ambient.mode.value
                                            : SkyMode::SHLightOnly);
            MLogInfoF(SceneAsset,"[EnvironmentAssetRegistry] 环境已加载: {} name={} mode={}",
                     label ? label : OS_TEXT("<memory>"), env_name,
                     mode_name ? mode_name : "<unknown>");
        }

        return asset;
    }

    EnvironmentAsset *EnvironmentAssetRegistry::RegisterFromFlat(const os_char *label,
                                                                 const uint8   *data,
                                                                 const uint64   size)
    {
        last_error.Clear();

        if (!data || size == 0)
        {
            last_error = "environment flat: 数据为空";
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}", last_error.c_str());
            return nullptr;
        }

        EnvironmentAsset temp_asset;
        AnsiString reason;
        if (!hgl::serialize::LoadAssetObjectFromBytes(temp_asset, data,
                                                      static_cast<size_t>(size), &reason))
        {
            last_error = "environment flat: 解码失败: ";
            last_error += reason;
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] FlatBuffers 解码失败: {} ({})",
                      label ? label : OS_TEXT("<memory>"), last_error.c_str());
            return nullptr;
        }

        if (!Validate(temp_asset.GetSpec(), last_error))
        {
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] 环境配置校验失败: {} ({})",
                      label ? label : OS_TEXT("<memory>"), last_error.c_str());
            return nullptr;
        }

        EnvironmentAsset *asset = Attach(std::move(const_cast<EnvironmentSpec&>(temp_asset.GetSpec())), label);

        if (asset)
        {
            const char *env_name = asset->GetEnvironmentName().IsEmpty()
                                 ? "<unnamed>" : asset->GetEnvironmentName().c_str();
            const char *mode_name = hgl::asset::generated::AssetEnumName_SkyMode(
                                        asset->GetSpec().ambient.mode.present
                                            ? asset->GetSpec().ambient.mode.value
                                            : SkyMode::SHLightOnly);
            MLogInfoF(SceneAsset,"[EnvironmentAssetRegistry] 环境已加载(FlatBuffers): {} name={} mode={}",
                     label ? label : OS_TEXT("<memory>"), env_name,
                     mode_name ? mode_name : "<unknown>");
        }

        return asset;
    }

    EnvironmentAsset *EnvironmentAssetRegistry::LoadFile(const OSString &path)
    {
        last_error.Clear();

        if (path.IsEmpty())
        {
            last_error = "environment: LoadFile 收到空路径";
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}", last_error.c_str());
            return nullptr;
        }

        const bool is_flat = IsEnvironmentFlatFile(path);
        const bool is_toml = IsEnvironmentTomlFile(path);

        if (!is_flat && !is_toml)
        {
            last_error  = "environment: 不是支持的环境资产文件（需 .env / .env.fb / .env.toml）：";
            last_error += AnsiString(reinterpret_cast<const char *>(ToU8String(path).c_str()));
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}", last_error.c_str());
            return nullptr;
        }

        EnvironmentAsset temp_asset;
        AnsiString reason;
        if (!hgl::serialize::LoadAssetObjectFromFile(temp_asset, path,
                                                     hgl::serialize::ArchiveFormat::Auto, &reason))
        {
            last_error = "environment: 装载失败: ";
            last_error += AnsiString(reinterpret_cast<const char *>(ToU8String(path).c_str()));
            last_error += " (";
            last_error += reason;
            last_error += ")";
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}", last_error.c_str());
            return nullptr;
        }

        if (!Validate(temp_asset.GetSpec(), last_error))
        {
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] 环境配置校验失败: {} ({})",
                      path.c_str(), last_error.c_str());
            return nullptr;
        }

        EnvironmentAsset *asset = Attach(std::move(const_cast<EnvironmentSpec&>(temp_asset.GetSpec())), path.c_str());

        if (asset)
        {
            const char *env_name = asset->GetEnvironmentName().IsEmpty()
                                 ? "<unnamed>" : asset->GetEnvironmentName().c_str();
            const char *mode_name = hgl::asset::generated::AssetEnumName_SkyMode(
                                        asset->GetSpec().ambient.mode.present
                                            ? asset->GetSpec().ambient.mode.value
                                            : SkyMode::SHLightOnly);
            MLogInfoF(SceneAsset,"[EnvironmentAssetRegistry] 环境已加载: {} name={} mode={}",
                     path.c_str(), env_name, mode_name ? mode_name : "<unknown>");
        }

        return asset;
    }

    bool EnvironmentAssetRegistry::LoadDirectory(const OSString &directory,
                                                 int *out_file_count,
                                                 int *out_error_count)
    {
        last_error.Clear();

        if (out_file_count)
            *out_file_count = 0;

        if (out_error_count)
            *out_error_count = 0;

        if (directory.IsEmpty() || !hgl::filesystem::Path(directory).IsDirectory())
        {
            last_error  = "environment: 目录不存在或不可访问: ";
            last_error += hgl::asset::AssetURISegmentToAnsi(directory);
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}", last_error.c_str());
            return false;
        }

        hgl::ValueArray<hgl::filesystem::FileInfo> file_list;

        if (hgl::filesystem::GetFileInfoList(file_list, directory, false, true, false) < 0)
        {
            last_error = "environment: 目录扫描失败";
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}（{}）", last_error.c_str(), directory.c_str());
            return false;
        }

        int file_count  = 0;
        int error_count = 0;

        for (int i = 0; i < file_list.GetCount(); ++i)
        {
            const hgl::filesystem::FileInfo &file = file_list[i];

            if (!file.is_file || !IsEnvironmentFile(OSString(file.name)))
                continue;

            if (LoadFile(OSString(file.fullname)))
                ++file_count;
            else
                ++error_count;
        }

        if (out_file_count)
            *out_file_count = file_count;

        if (out_error_count)
            *out_error_count = error_count;

        MLogInfoF(SceneAsset,"[EnvironmentAssetRegistry] 环境目录加载完成: directory={} loaded={} errors={} total={}",
                 directory.c_str(), file_count, error_count, assets.GetCount());

        return true;
    }

    EnvironmentAsset *EnvironmentAssetRegistry::GetOrLoadURI(const OSString &uri)
    {
        last_error.Clear();

        if (uri.IsEmpty())
        {
            last_error = "environment: GetOrLoadURI 收到空 URI";
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}", last_error.c_str());
            return nullptr;
        }

        const hgl::asset::AssetURI parsed =
            hgl::asset::AssetURI::Parse(uri, hgl::asset::AssetType::Environment);

        if (parsed.HasType() && parsed.type != hgl::asset::AssetType::Environment)
        {
            last_error  = "environment: URI 类型不是环境配置（实际 type=\"";
            last_error += hgl::asset::GetAssetTypeName(parsed.type);
            last_error += "\"）：";
            last_error += hgl::asset::AssetURISegmentToAnsi(uri);

            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}", last_error.c_str());
            return nullptr;
        }

        // `env:@<name>`（省略来源）⇒ 按名字查表；其余按路径。
        if (!parsed.IsFile() && !parsed.target.IsEmpty() && parsed.target[0] == OS_TEXT('@'))
        {
            const OSString name = parsed.target.GetSubString(1);
            const AnsiString ansi_name = hgl::asset::AssetURISegmentToAnsi(name);

            EnvironmentAsset *asset = FindByName(ansi_name.c_str());

            if (!asset)
            {
                last_error  = "environment: 环境名未注册：";
                last_error += ansi_name;
                MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}", last_error.c_str());
            }

            return asset;
        }

        if (parsed.source == hgl::asset::AssetSourceKind::RenderTarget)
        {
            last_error  = "environment: 环境配置不支持 rt: 来源：";
            last_error += hgl::asset::AssetURISegmentToAnsi(uri);
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] {}", last_error.c_str());
            return nullptr;
        }

        OSString target_path = parsed.target;
        if (!hgl::filesystem::FileExist(target_path))
        {
            if (hgl::filesystem::FileExist(target_path + OS_TEXT(".env")))
                target_path += OS_TEXT(".env");
            else if (hgl::filesystem::FileExist(target_path + OS_TEXT(".env.fb")))
                target_path += OS_TEXT(".env.fb");
            else if (hgl::filesystem::FileExist(target_path + OS_TEXT(".env.toml")))
                target_path += OS_TEXT(".env.toml");
        }

        if (EnvironmentAsset *cached = FindAssetByPath(target_path))
            return cached;

        LoadFile(target_path);

        // 读盘成功但句柄为空的唯一可能是解析/校验失败，`last_error` 已由上层写好
        return FindAssetByPath(target_path);
    }

    EnvironmentAsset *EnvironmentAssetRegistry::FindByName(const char *name) const
    {
        if (!name || !name[0])
            return nullptr;

        for (int i = 0; i < assets.GetCount(); ++i)
        {
            EnvironmentAsset *asset = assets.GetElementPointerAtPosition(i);

            if (asset && !asset->GetEnvironmentName().IsEmpty()
             && hgl::stricmp(asset->GetEnvironmentName().c_str(), name) == 0)
                return asset;
        }

        return nullptr;
    }

    EnvironmentAsset *EnvironmentAssetRegistry::FindAssetByPath(const OSString &path) const
    {
        if (path.IsEmpty())
            return nullptr;

        for (int i = 0; i < assets.GetCount(); ++i)
        {
            EnvironmentAsset *asset = assets.GetElementPointerAtPosition(i);

            if (asset && asset->GetSourcePath() == path)
                return asset;
        }

        return nullptr;
    }

    EnvironmentAsset *EnvironmentAssetRegistry::FindByResourceId(const U8String &resource_id) const
    {
        for (int i = 0; i < assets.GetCount(); ++i)
        {
            EnvironmentAsset *asset = assets.GetElementPointerAtPosition(i);

            if (asset && asset->GetResourceId() == resource_id)
                return asset;
        }

        return nullptr;
    }

    EnvironmentAsset *EnvironmentAssetRegistry::GetAssetAt(const int index) const
    {
        if (index < 0 || index >= assets.GetCount())
            return nullptr;

        return assets.GetElementPointerAtPosition(index);
    }

    bool EnvironmentAssetRegistry::Clear()
    {
        // R2-b：整体清理不得绕过单条退休的份额门。仍有消费者在世 ⇒ 一个字节都不动
        // （身份、载荷、份额全保留），由调用方如实阻塞并可重试。
        const uint32 live_shares = LiveShareCount();

        if (live_shares != 0)
        {
            MLogErrorF(SceneAsset,"[EnvironmentAssetRegistry] Clear 被拒绝：仍有 {} 份消费者份额在世（保留资产，待归还后重试）", live_shares);
            return false;
        }

        // c52：身份作废要等身份已不可解析之后才受理（权威仍判存活时 `Forget`
        // 返回 IdentityAlive 并原样保留），因此全程先收集身份，最后统一作废。
        ValueArray<EnvironmentHandle> share_handles;

        SnapshotHandles(share_handles);

        // 倒序遍历：每轮 i 恒为末元素，`DetachByValue` 不会把未处理的元素换进来。
        for (int i = assets.GetCount() - 1; i >= 0; --i)
        {
            EnvironmentAsset *const asset = assets.GetElementPointerAtPosition(i);
            const EnvironmentHandle handle = HandleOf(asset);

            // 身份层：先失效，再决定物理销毁（借用中由槽表扣留，归还后收割）。
            EnvironmentAsset *handed_back = nullptr;
            const EnvironmentSlotMap::ReleaseResult identity =
                handle.IsValid() ? slot_map.ReleaseSlot(handle, handed_back)
                                 : EnvironmentSlotMap::ReleaseResult::Failed;

            EnvironmentAsset *detached = asset;
            assets.DetachElementByPointer(detached);     // 摘掉所有权，责任唯一

            if (identity == EnvironmentSlotMap::ReleaseResult::Released)
                delete (handed_back ? handed_back : asset);
            else if (identity == EnvironmentSlotMap::ReleaseResult::DeferredUses)
                { /* 槽表扣留，归还后由 ~slot_map 收尾 */ }
            else if (!handle.IsValid() || slot_map.BorrowCountOf(handle) == 0)
                delete asset;                   // 从未入表 / 无借用 ⇒ 可直接销毁
        }

        // 兜底：在途预留等不在 assets 里的槽位同样必须失效。
        slot_map.InvalidateAll();

        ForgetShares(share_handles);

        last_error.Clear();
        return true;
    }

    // ── c52-environment：身份级退休与消费者份额 ──────────────────────────────
    //
    // 最后归还**不安装钩子**（见头文件 `SetHolders` 的说明）。

    void EnvironmentAssetRegistry::ReconcileLastReturns()
    {
        if (!holders_)
            return;

        // 只在确实存在待交接记录时扫表：`PendingReturnCount` 是 O(1)。
        if (holders_->PendingReturnCount() == 0)
            return;

        ValueArray<EnvironmentHandle> handles;
        SnapshotHandles(handles);

        for (int i = 0; i < handles.GetCount(); ++i)
        {
            const EnvironmentHandle handle = handles[i];

            // 已受理退休的身份：占位就是退休责任，撤销会丢责任（清单先于撤销判断）。
            if (IsClosing(handle))
                continue;

            if (holders_->HasPendingReturn(handle))
                holders_->WithdrawPendingReturn(handle);
        }
    }

    RetireExecuteStatus EnvironmentAssetRegistry::OnExecuteRetirement(void *owner,
                                                                     const EnvironmentHandle handle,
                                                                     void *)
    {
        EnvironmentAssetRegistry *const self = static_cast<EnvironmentAssetRegistry *>(owner);

        if (!self || !handle.IsValid())
            return RetireExecuteStatus::RejectedStale;

        EnvironmentAsset *const asset = self->slot_map.PeekForDiagnostics(handle);

        if (!asset)
            return RetireExecuteStatus::RejectedStale;

        // 还有消费者声明要长期持有它 ⇒ 等最后一份归还。归零时**不会**自动重新受理
        // （没有最后归还钩子）：这份记录仍在簿里，下一次 `PumpRetirement()` 会在
        // 份额归零后重试到这里，因此等待不会「永远等不到下一次尝试」。
        if (self->HasShares(handle))
            return RetireExecuteStatus::Waiting;

        EnvironmentAsset *handed_back = nullptr;

        switch (self->slot_map.ReleaseSlot(handle, handed_back))
        {
            case EnvironmentSlotMap::ReleaseResult::Released:
                // 必须先摘掉拥有型数组的引用，再销毁（否则双份释放）。
                self->DetachFromAssets(handed_back ? handed_back : asset);

                if (handed_back)
                    delete handed_back;

                return RetireExecuteStatus::Retired;

            case EnvironmentSlotMap::ReleaseResult::DeferredUses:
                // 身份已失效、载荷被槽表扣留到借用归还 —— 退役已发生。
                self->DetachFromAssets(asset);
                return RetireExecuteStatus::Retired;

            default:
                // 身份/容量未能变更 ⇒ 责任仍在，下一轮重试。
                return RetireExecuteStatus::Waiting;
        }
    }

    void EnvironmentAssetRegistry::DetachFromAssets(EnvironmentAsset *asset)
    {
        if (!asset)
            return;

        // `DetachByValue` 只断开所有权、不 delete；erase 会让后续元素左移，
        // 因此本函数一次只处理一条（退休执行器每条只调一次）。
        EnvironmentAsset *detached = asset;
        assets.DetachElementByPointer(detached);
    }

    void EnvironmentAssetRegistry::ForgetShares(const ValueArray<EnvironmentHandle> &handles) noexcept
    {
        if (!holders_)
            return;

        for (int i = 0; i < handles.GetCount(); ++i)
            holders_->Forget(handles[i]);
    }
}//namespace hgl::scene
