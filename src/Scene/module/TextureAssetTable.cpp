#include<hgl/scene/module/TextureAssetTable.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/vulkan/assets/RenderTargetAsset.h>
#include<hgl/scene/assets/TextureArraySpec.h>
#include<hgl/core/ResourceTelemetryLedger.h>
#include<hgl/core/ResourceRegistryTransaction.h>
#include<hgl/asset/LoadedFile.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>



namespace hgl::scene
{
    void TextureAssetTable::ReleaseAll()
    {
        // R2-b：整体清理不得绕过单条退休的份额门。仍有消费者在世 ⇒ 一个字节都不动
        // （身份、载荷、份额全保留），由调用方如实阻塞并可重试。
        //
        // 未接线（`holders == nullptr`）时保持接线前行为：测试与工具的单表重置。
        if (holders)
        {
            const uint32 live_shares = holders->LiveShareCount();

            if (live_shares != 0)
            {
                MLogErrorF(SceneModule,"[TextureAssetTable] ReleaseAll 被拒绝：仍有 {} 份纹理消费者份额在世（保留纹理与句柄，待归还后重试）", live_shares);
                return;
            }
        }

        // 先让**全部句柄失效**，再动手销毁：两者顺序不可换。
        // 反过来的话，delete 与消费方一次 Resolve 之间会出现"句柄仍然有效、对象已没了"
        // 的窗口 —— 这正是句柄化要消灭的那种窗口。
        slot_map.InvalidateAll();

        // c24c-texture-shares：身份已全部失效 ⇒ 份额槽位上的「待交接责任」不再可履行，
        // 必须在此作废，否则反复「建表 → 关闭」会把份额容量永久占满。
        // 份额对象本身（在消费者手里）不受影响：它们的归还路径会走 StaleShare 分支。
        if (holders)
        {
            for (int i = 0; i < handles.GetCount(); ++i)
                holders->Forget(handles[i]);
        }

        // T3c：身份已全部失效 ⇒ 请求索引也随之作废（在途壳体仍留在表里，但已不可达）。
        async_requests.Clear();
        upload_handles.Clear();
        handle_by_resource_id.Clear();

        if (assets.GetCount() <= 0)
            return;

        // T1（rh4-texture-owner）：在途壳体一律不销毁。
        //
        // T4 起上传/读盘回调都不再持裸壳体指针（按 request_id / task_id 回表取句柄再
        // 解析），因此「此刻 delete」在安全上已可行；但本表只在关机/重载时调用
        // ReleaseAll，保留这些壳体不增加可达性风险，却保留了 T1 验收时的内存对账口径
        // （O1 的 leak_and_report）。故此处不改变行为，只把理由更正为现状。
        // 身份已在上面 InvalidateAll，消费方与回调都不可达 ⇒ 等下一次 ReleaseAll 回收。
        int kept = 0;

        for (int i = 0; i < assets.GetCount(); ++i)
        {
            TextureAsset *asset = assets[i];

            if (!asset)
                continue;

            if (asset->IsAsyncRequested())
            {
                // T2：handles 与 assets 必须一起压缩，失配即缺陷
                assets[kept] = asset;
                handles[kept] = handles[i];
                ++kept;
                continue;
            }

            asset->Release();
            delete asset;
        }

        if (kept < assets.GetCount())
        {
            assets.Delete(kept, assets.GetCount() - kept);
            handles.Delete(kept, handles.GetCount() - kept);
        }

        if (kept > 0)
        {
            MLogWarningF(SceneModule,"[TextureAssetTable] {} 个纹理仍在途，壳体延迟到下次 ReleaseAll 回收", kept);
            GetResourceTelemetryLedger().Publish(this, slot_map, sizeof(TextureAsset));
        }
    }

    // ── T3c：异步读盘请求索引 ───────────────────────────────────────────────

    bool TextureAssetTable::HasUnprovenUses(const TextureHandle handle) const
    {
        if (!use_index_provider || !handle.IsValid())
            return false;

        // 租约在本函数作用域内持有：查询期间索引不会被并发销毁。
        ::hgl::render::vulkan::ResourceUseIndexAccess index_access = use_index_provider(use_index_user);
        ::hgl::render::vulkan::ResourceUseIndex *const index = index_access.Get();

        if (!index)
            return false;   // 门未接线/索引不可用 ⇒ 保持接线前行为，不声称有证据

        TextureAsset *const asset = ResolveAsset(handle);

        if (!asset)
            return false;

        ::hgl::render::vulkan::Texture *const texture = asset->GetTexture();

        if (!texture || !texture->HasHandle())
            return false;   // 尚未驻留或没有本体身份：没有可查询的证据

        const ::hgl::render::vulkan::ResourceIdentity identity = ::hgl::render::vulkan::MakeResourceIdentity(texture->GetHandle());

        if (!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
            return false;

        ::hgl::render::vulkan::UseIndexReport report;

        switch (index->Query(identity, report))
        {
            case ::hgl::render::vulkan::UseIndexVerdict::Pending:      // 仍有在飞/未没收的用途
            case ::hgl::render::vulkan::UseIndexVerdict::Unknown:      // 不可判定
                return true;

            default:                            // Complete / Empty / Unindexed
                return false;
        }
    }

    bool TextureAssetTable::RetireAdmission(const TextureHandle handle) const
    {
        if (!handle.IsValid())
            return false;

        const TextureAsset *asset = ResolveAsset(handle);

        if (!asset)
            return false;

        // C03 证据门：仍有已证实的在飞用途 ⇒ 拒绝，等用途收口后再退休。
        if (HasUnprovenUses(handle))
            return false;

        // 在途壳体的上传回调仍会按 request_id / task_id 回表取句柄，此刻摘除会让
        // 回调踩空。与 ReleaseAll 的在途例外同口径：拒绝，等落地后再退役。
        if (asset->IsAsyncRequested())
            return false;

        if (slot_map.BorrowCountOf(handle) > 0)
            return false;

        // c24c-texture-shares：还有消费者声明要长期持有它 ⇒ 拒绝。
        //
        // 与借用是两回事：借用是「描述符写入这段窗口」，份额是「我拿它当资源用」。
        // 最后一份归还时由 `TextureManager` 的最后归还钩子重新泊入退休请求簿，
        // 因此这里拒绝不会让退休永远等不到下一次尝试。
        //
        // c24e：静默退休同样共用这条判据 —— GPU 静默不证明消费者已经放手。
        if (holders && holders->HasAny(handle))
            return false;

        return true;
    }

    bool TextureAssetTable::RetireTextureAsset(const TextureHandle handle, const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                               const char *reason)
    {
        using TextureRetireRing = ::hgl::render::vulkan::ResourceRetirementRing<TextureAssetTag, TextureAsset>;

        TextureAsset *asset = ResolveAsset(handle);

        if (!asset)
            return false;

        // c24d-material-texture-uses：材质采样路径的**独立**证据来源。
        //
        // bindless 材质采样由着色器按材质纹理行号间接寻址，CPU 在录制期无法枚举
        // 一次 draw 采了哪几张图，因此无法登记成命令单元用途（`ResourceUseSet`
        // 还有 48 槽的编译期硬上限）。这条路径的权威证据只能是**行本身**：
        // 只要还有任何材质纹理引用行指着这张图（含已进延迟回收但未收割的行），
        // 收走它就是让在飞提交按行号采到已释放的图像。
        //
        // 与用途索引互不替代：索引回答「有没有命令单元登记了在飞用途」，
        // 行可达性回答「材质行还指着这张图」。二者取并集才是完整判据。
        // 只在普通路径追加：静默点之后不再有新提交能消费这些行。
        if (owner && owner->HasLiveMaterialTextureReferences(asset->GetTexture()))
        {
            if (!row_reference_block_logged_)
            {
                row_reference_block_logged_ = true;
                MLogWarningF(SceneModule,"[TextureAssetTable] 纹理退休被材质行引用挡住（行可达性证据）: 纹理仍被至少一条活着的材质纹理引用行指着，退休推迟到行回收之后");
            }

            return false;
        }

        if (!RetireAdmission(handle))
            return false;

        const bool retired_has_source_identity =
            !asset->GetFilename().IsEmpty()
            || asset->IsRenderTarget()
            || asset->IsTextureArray()
            || asset->HasMipStreaming();
        const U8String retired_resource_id =
            retired_has_source_identity ? asset->GetResourceId() : U8String();
        const TextureRetireRing::RetireResult result = texture_retire_ring_.RetireDetailed(handle, token, reason);

        if (result != TextureRetireRing::RetireResult::Retired &&
            result != TextureRetireRing::RetireResult::RetiredPendingUses)
            return false;

        // 身份此刻已失效。两张回调索引必须同步摘除，否则迟到的上传任务会反查到
        // 一个解析不出对象的句柄（虽 fail-closed，索引却会长期滞留）。
        EraseRequestOf(handle);

        // c24c-texture-shares：身份已死 ⇒ 份额槽位上的待交接责任不可履行，就地作废。
        if (holders)
            holders->Forget(handle);

        ValueArray<uint64_t> stale_tasks;

        for (const auto &[task_id, mapped] : upload_handles)
        {
            if (mapped == handle)
                stale_tasks.Add(task_id);
        }

        for (int i = 0; i < stale_tasks.GetCount(); ++i)
            upload_handles.DeleteByKey(stale_tasks[i]);

        // 身份已失效：资源 ID 索引同步摘除（保留陈旧项会返回已死句柄）。
        if (!retired_resource_id.IsEmpty())
            handle_by_resource_id.DeleteByKey(AnsiString(
                reinterpret_cast<const char *>(retired_resource_id.c_str()),
                static_cast<int>(retired_resource_id.Length())));

        // 归还表持有的那一份引用：MetaObject 的归零策略只卸载负载，而
        // TextureAsset::OnUnloadPayload 仅放弃观察权，不销毁 Texture 本体。
        // 物理 delete 由退役队列在 GPU 证明完成后经 Ledger 执行 —— 这里绝不 delete。
        asset->Release();

        // assets / handles 严格同序同长：按句柄定位后保序删除。
        for (int i = 0; i < handles.GetCount(); ++i)
        {
            if (handles[i] == handle)
            {
                assets.Delete(i, 1);
                handles.Delete(i, 1);
                break;
            }
        }

        return true;
    }

    bool TextureAssetTable::RetireTextureAssetOnQuiesce(const TextureHandle handle, const bool quiesce_proven,
                                                        const char *reason)
    {
        using TextureRetireRing = ::hgl::render::vulkan::ResourceRetirementRing<TextureAssetTag, TextureAsset>;

        if (!quiesce_proven)
            return false;

        if (!handle.IsValid())
            return true;

        // c24e：与普通退休共用同一份消费者证据判据（身份/在飞用途/异步回调/
        // 借用/份额）。静默只放宽「GPU 完成证据」，不放宽「还有人要用它」。
        TextureAsset *asset = ResolveAsset(handle);

        if (!asset)
            return true;

        if (!RetireAdmission(handle))
            return false;

        const bool retired_has_source_identity =
            !asset->GetFilename().IsEmpty()
            || asset->IsRenderTarget()
            || asset->IsTextureArray()
            || asset->HasMipStreaming();
        const U8String retired_resource_id =
            retired_has_source_identity ? asset->GetResourceId() : U8String();
        const TextureRetireRing::RetireResult result =
            texture_retire_ring_.RetireQuiesced(handle, quiesce_proven, reason);

        if (result != TextureRetireRing::RetireResult::Retired &&
            result != TextureRetireRing::RetireResult::RetiredPendingUses)
            return false;

        if (result == TextureRetireRing::RetireResult::RetiredPendingUses)
            asset->Release();

        if (!retired_resource_id.IsEmpty())
            handle_by_resource_id.DeleteByKey(AnsiString(
                reinterpret_cast<const char *>(retired_resource_id.c_str()),
                static_cast<int>(retired_resource_id.Length())));

        EraseRequestOf(handle);

        ValueArray<uint64_t> stale_tasks;

        for (const auto &[task_id, mapped] : upload_handles)
        {
            if (mapped == handle)
                stale_tasks.Add(task_id);
        }

        for (int i = 0; i < stale_tasks.GetCount(); ++i)
            upload_handles.DeleteByKey(stale_tasks[i]);

        for (int i = 0; i < handles.GetCount(); ++i)
        {
            if (handles[i] == handle)
            {
                assets.Delete(i, 1);
                handles.Delete(i, 1);
                break;
            }
        }

        return true;
    }

    int TextureAssetTable::PumpTextureRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle)
    {
        // PumpEnqueued 而非 Pump：本表另有独立 CPU 收割者 ReleaseAll()，
        // Pump 会吞下整个 pending_released，无匹配 waiting 者永久泄漏。
        return texture_retire_ring_.PumpEnqueued(oracle);
    }

    void TextureAssetTable::EraseRequestOf(const TextureHandle handle, const uint64_t keep_request_id)
    {
        if (async_requests.GetCount() <= 0)
            return;

        // 同一句柄换请求号的场景极少（取消后重提交），按在途数线性扫即可；
        // 这里不做「句柄 → request_id」反向表，避免为一条冷路径再存一份镜像。
        ValueArray<uint64_t> stale;

        for (const auto &[request_id, mapped] : async_requests)
        {
            if (mapped == handle && request_id != keep_request_id)
                stale.Add(request_id);
        }

        for (int i = 0; i < stale.GetCount(); ++i)
            async_requests.DeleteByKey(stale[i]);
    }

    bool TextureAssetTable::MarkAsyncRequested(const TextureHandle handle, const uint64_t request_id)
    {
        TextureAsset *asset = ResolveAsset(handle);

        if (!asset || request_id == 0)
            return(false);

        // 事务次序：先落索引、后动资产状态。request_id 单调唯一，新条目不会与
        // 旧项冲突；Add 失败则保持原状返回 false，由调用方下帧重试 —— 绝不能
        // 把资产标成在途而回调反查不到句柄（那会让它永久停在 Loading）。
        if (!async_requests.Add(request_id, handle))
        {
            MLogWarningF(SceneModule,"[TextureAssetTable] 异步请求索引写入失败：request={}",
                        static_cast<unsigned long long>(request_id));
            return(false);
        }

        EraseRequestOf(handle, request_id);

        asset->MarkAsyncRequested(request_id);

        return(true);
    }

    bool TextureAssetTable::ClearAsyncRequest(const TextureHandle handle)
    {
        TextureAsset *asset = ResolveAsset(handle);

        if (!asset)
            return(false);

        asset->ClearAsyncRequest();
        EraseRequestOf(handle);

        return(true);
    }

    TextureHandle TextureAssetTable::FindHandleByRequest(const uint64_t request_id) const
    {
        if (request_id == 0)
            return(TextureHandle());

        const TextureHandle *mapped = async_requests.GetValuePointer(request_id);

        if (!mapped || !mapped->IsValid())
            return(TextureHandle());

        // 回表核验：完成/失败路径由资产自己置位（上传任务持有壳体），索引可能是陈旧的。
        // 陈旧项只留在索引里占位，不在这里改容器（本函数是 const 查询路径）。
        const TextureAsset *asset = ResolveAsset(*mapped);

        if (!asset
         || !asset->IsAsyncRequested()
         || asset->GetAsyncRequestID() != request_id)
            return(TextureHandle());

        return(*mapped);
    }

    int TextureAssetTable::GetAsyncRequestCount() const
    {
        int count = 0;

        for (const auto &[request_id, mapped] : async_requests)
        {
            const TextureAsset *asset = mapped.IsValid() ? ResolveAsset(mapped) : nullptr;

            if (asset
             && asset->IsAsyncRequested()
             && asset->GetAsyncRequestID() == request_id)
                ++count;
        }

        return(count);
    }

    // ── T4：GPU 上传任务索引 ────────────────────────────────────────────────

    bool TextureAssetTable::RegisterUploadTask(const uint64_t task_id, const TextureHandle handle)
    {
        if (task_id == 0 || !handle.IsValid())
            return(false);

        // 同一 task_id 不可能重复使用（单调递增），但 ReleaseAll 之前旧条目可能还在：
        // 覆盖语义由先删后加保证。
        upload_handles.DeleteByKey(task_id);

        if (!upload_handles.Add(task_id, handle))
        {
            // 索引只是回填路径的加速结构：加不进也绝不能影响上传本身，
            // 但要把语义说清楚 —— 回调将解析不到句柄，从而销毁这趟上传结果。
            MLogErrorF(SceneModule,"[TextureAssetTable] GPU 上传任务索引写入失败：task={}",
                      static_cast<unsigned long long>(task_id));
            return(false);
        }

        return(true);
    }

    TextureHandle TextureAssetTable::TakeUploadHandle(const uint64_t task_id)
    {
        if (task_id == 0)
            return(TextureHandle());

        const TextureHandle *mapped = upload_handles.GetValuePointer(task_id);

        if (!mapped)
            return(TextureHandle());

        const TextureHandle handle = *mapped;

        upload_handles.DeleteByKey(task_id);

        return(handle);
    }

    bool TextureAssetTable::RegisterAsset(TextureAsset *asset, TextureHandle *out_handle)
    {
        if (!asset)
            return false;

        // 容器容量先备齐：提交之后的入表不允许再分配，否则「身份已发、表里没有」
        // 的窗口会重新出现。handles 与 assets 同序增长，两枚都得预留。
        try
        {
            assets.Reserve(assets.GetCount() + 1);
            handles.Reserve(handles.GetCount() + 1);
        }
        catch (...)
        {
            MLogErrorF(SceneModule,"[TextureAssetTable] 资产表扩容失败，资产未入表");
            return false;
        }

        ResourceRegistryTransaction<TextureAssetTag, TextureAsset> tx;

        if (tx.PrepareUnnamed(slot_map, asset) != RegistryPrepareResult::Ok)
        {
            MLogErrorF(SceneModule,"[TextureAssetTable] 纹理身份预留失败，资产未入表");
            return false;
        }

        const TextureHandle handle = tx.Commit();

        if (!handle.IsValid())
        {
            MLogErrorF(SceneModule,"[TextureAssetTable] 纹理身份提交被否决，资产未入表");
            return false;
        }

        assets.Add(asset);
        handles.Add(handle);

        const bool has_source_identity =
            !asset->GetFilename().IsEmpty()
            || asset->IsRenderTarget()
            || asset->IsTextureArray()
            || asset->HasMipStreaming();
        if (has_source_identity)
        {
            const U8String resource_id = asset->GetResourceId();
            if (!resource_id.IsEmpty())
            {
                const AnsiString key(reinterpret_cast<const char *>(resource_id.c_str()),
                                     static_cast<int>(resource_id.Length()));
                if (handle_by_resource_id.GetValuePointer(key))
                    handle_by_resource_id.Update(key, handle);
                else
                    handle_by_resource_id.Add(key, handle);
            }
        }

        if (out_handle)
            *out_handle = handle;

        // 遥测（P4-4）：把本表的健康度推给全局账本。
        GetResourceTelemetryLedger().Publish(this, slot_map, sizeof(TextureAsset));
        return true;
    }

    TextureAsset *TextureAssetTable::ResolveAsset(const TextureHandle handle) const
    {
        return const_cast<GenerationalSlotMap<TextureAssetTag, TextureAsset> &>(slot_map)
            .PeekForDiagnostics(handle);
    }

    TextureHandle TextureAssetTable::HandleOf(const TextureAsset *asset) const
    {
        return slot_map.FindHandle(asset);
    }

    TextureHandle TextureAssetTable::FindHandleByResourceId(const U8String &resource_id) const
    {
        if (resource_id.IsEmpty())
            return TextureHandle();

        const AnsiString key(reinterpret_cast<const char *>(resource_id.c_str()),
                             static_cast<int>(resource_id.Length()));
        const TextureHandle *stored = handle_by_resource_id.GetValuePointer(key);
        if (stored && stored->IsValid())
        {
            const TextureAsset *asset = ResolveAsset(*stored);
            if (asset && asset->GetResourceId() == resource_id)
                return *stored;
        }

        // 包装纹理（无来源身份，ID 由本体 ID 派生）未在入表时建索引：
        // 首次查询时惰性补建，避免登记点过早触达纹理本体。
        const int count = assets.GetCount() < handles.GetCount() ? assets.GetCount() : handles.GetCount();
        for (int i = 0; i < count; ++i)
        {
            TextureAsset *asset = assets[i];
            if (!asset)
                continue;

            const bool has_source_identity =
                !asset->GetFilename().IsEmpty()
                || asset->IsRenderTarget()
                || asset->IsTextureArray()
                || asset->HasMipStreaming();
            if (has_source_identity)
                continue;

            if (asset->GetResourceId() != resource_id)
                continue;

            const TextureHandle handle = handles[i];
            if (!ResolveAsset(handle))
                continue;

            if (handle_by_resource_id.GetValuePointer(key))
                handle_by_resource_id.Update(key, handle);
            else
                handle_by_resource_id.Add(key, handle);
            return handle;
        }

        return TextureHandle();
    }

    GenerationalSlotMap<TextureAssetTag, TextureAsset>::Stats
        TextureAssetTable::GetHandleStats() const
    {
        return slot_map.GetStats();
    }

    TextureHandle TextureAssetTable::CreateFromFilename(const OSString &filename, bool auto_mipmaps)
    {
        if (filename.IsEmpty())
        {
            MLogErrorF(SceneModule,"[TextureAssetTable] CreateTextureAsset 收到空文件名");
            return(TextureHandle());
        }

        // 作者可以直接写 `rt:GBuffer:depth`：解析后落到 RenderTarget 句柄表，
        // 由 RenderTargetManager 在附件创建时绑定，完全不读盘。
        // 先做无扩展名探测：`texoct:x`/`texcube:x`/`x` 补全成带容器别名的规范名，
        // 后续 Parse、去重键、meta.source_path 全部使用补全后的文本。
        const TextureURI uri=TextureURI::Parse(ProbeTextureURI(filename));

        if (!uri.IsValid())
        {
            MLogErrorF(SceneModule, "[TextureAssetTable] 纹理 URI 非法：{}", filename.c_str());
            return(TextureHandle());
        }

        if (uri.IsRenderTarget())
            return(GetOrCreateRenderTarget(uri.path, uri.attachment));

        if (uri.IsTextureArray())
            return(GetOrCreateTextureArray(uri));

        // 规范化键 ⇒ "res/a.Tex2D"、"res\\a.Tex2D"、"RES/./a.Tex2D" 归到同一个句柄。
        // 判等要连 source_kind 一起看：同一路径用 `file:` 和 `cubefile:` 引用是两张不同的纹理。
        const OSString key=MakeLoadedFileKey(uri.path);

        for (int i = 0; i < assets.GetCount(); ++i)
        {
            TextureAsset *exist=assets[i];

            if (exist && !exist->HasMipStreaming()
                && exist->GetSourceKind() == uri.kind
                && exist->GetAutoMipmaps() == auto_mipmaps
                && MakeLoadedFileKey(exist->GetFilename()) == key)
            {
                // 追踪用：命中已有句柄 ⇒ 谁在引用它（配方名由调用方 MaterialRecipeRegistry 打）
                MLogVerboseF(SceneModule,"[TextureAssetTable] 纹理句柄命中已有：#{} {}",
                            i, ToU8String(uri.raw).c_str());
                // 按下标取句柄：handles 与 assets 同序，省掉 HandleOf 的第二次线性扫描
                return(handles[i]);
            }
        }

        TextureAsset *asset=new TextureAsset(owner);

        if (!asset->SetupFromFilename(uri.raw, auto_mipmaps))
        {
            delete asset;
            return(TextureHandle());
        }

        TextureHandle handle;

        if (!RegisterAsset(asset, &handle))
        {
            delete asset;
            return(TextureHandle());
        }

        // 追踪用：句柄入表 = 进入 TextureStreamingSystem 的工作集（之后会被无条件读盘）。
        // 想知道"这个文件是谁要开的"，往上看同一条 URI 的 [MaterialRecipeRegistry] 归属日志。
        MLogDebugF(SceneModule,"[TextureAssetTable] 纹理句柄入表：#{}（total={}）{} auto_mip={}",
                  assets.GetCount()-1, assets.GetCount(),
                  ToU8String(uri.raw).c_str(), auto_mipmaps?1:0);

        return(handle);
    }

    TextureHandle TextureAssetTable::CreateMipStreamingFromFilename(const OSString &filename,const TextureMipPolicy &policy)
    {
        if(filename.IsEmpty()||!policy.max_dimension||!policy.initial_mip_limit)
        {
            MLogErrorF(SceneModule,"[TextureAssetTable] 流送纹理策略或来源非法");
            return TextureHandle();
        }
        const TextureURI uri=TextureURI::Parse(ProbeTextureURI(filename));
        if(!uri.IsValid()||uri.IsRenderTarget())
        {
            MLogErrorF(SceneModule,"[TextureAssetTable] 流送纹理仅接受文件或数组来源：{}",filename.c_str());
            return TextureHandle();
        }
        const bool is_array=uri.IsTextureArray();
        const OSString key=is_array?ResolveTextureArraySpecPath(uri):MakeLoadedFileKey(uri.path);
        if(key.IsEmpty())
        {
            MLogErrorF(SceneModule,"[TextureAssetTable] 流送数组 URI 无法解析规约路径：{}",filename.c_str());
            return TextureHandle();
        }
        for(int i=0;i<assets.GetCount();++i)
        {
            TextureAsset *exist=assets[i];
            if(!exist||!exist->HasMipStreaming()||exist->GetSourceKind()!=uri.kind
               ||exist->GetMipMaxDimension()!=policy.max_dimension
               ||exist->GetMipInitialLimit()!=policy.initial_mip_limit) continue;
            const OSString exist_key=is_array
                ?ResolveTextureArraySpecPath(TextureURI::Parse(exist->GetTextureArrayURI()))
                :MakeLoadedFileKey(exist->GetFilename());
            if(exist_key==key)
                return handles[i];
        }
        TextureAsset *asset=new TextureAsset(owner);
        asset->SetMipStreamingPolicy(policy);
        const bool setup_ok=is_array
            ?asset->SetupFromTextureArrayURI(uri.ToString())
            :asset->SetupFromFilename(uri.raw,false);
        if(!setup_ok)
        {
            delete asset;
            return TextureHandle();
        }
        asset->SetMipStreamingPolicy(policy);
        TextureHandle handle;
        if(!RegisterAsset(asset,&handle))
        {
            delete asset;
            return TextureHandle();
        }
        return handle;
    }

    TextureHandle TextureAssetTable::GetOrCreateTextureArray(const TextureURI &uri)
    {
        const OSString uri_text=uri.ToString();
        const OSString spec_path=ResolveTextureArraySpecPath(uri);

        if (spec_path.IsEmpty())
        {
            MLogErrorF(SceneModule, "[TextureAssetTable] 纹理数组 URI 无法解析出规约路径：{}", uri.raw.c_str());
            return(TextureHandle());
        }

        for (int i = 0; i < assets.GetCount(); ++i)
        {
            TextureAsset *exist=assets[i];

            if (!exist || !exist->IsTextureArray() || exist->HasMipStreaming())
                continue;

            const OSString exist_path=ResolveTextureArraySpecPath(TextureURI::Parse(exist->GetTextureArrayURI()));
            if (!exist_path.IsEmpty() && exist_path == spec_path)
                return(handles[i]);
        }

        TextureAsset *asset=new TextureAsset(owner);

        if (!asset->SetupFromTextureArrayURI(uri_text))
        {
            delete asset;
            return(TextureHandle());
        }

        TextureHandle handle;

        if (!RegisterAsset(asset, &handle))
        {
            delete asset;
            return(TextureHandle());
        }

        // 数组句柄只登记 URI 与规约路径；规约读取、建空数组和逐层读取/上传
        // 全部由 TextureStreamingSystem 异步驱动，创建期不阻塞在磁盘/GPU 上。
        MLogDebugF(SceneModule,"[TextureAssetTable] 纹理数组句柄入表：#{}（total={}）{} spec={}",
                  assets.GetCount()-1, assets.GetCount(),
                  ToU8String(uri_text).c_str(), ToU8String(spec_path).c_str());

        return(handle);
    }

    TextureHandle TextureAssetTable::FindRenderTarget(const OSString &target, const OSString &attachment) const
    {
        if (target.IsEmpty())
            return(TextureHandle());

        const OSString &att=attachment.IsEmpty()?OSString(kTextureURIAttachmentColor):attachment;

        for (int i = 0; i < assets.GetCount(); ++i)
        {
            TextureAsset *exist=assets[i];

            if (!exist || !exist->IsRenderTarget())
                continue;

            if (exist->GetRenderTargetName() == target
                && exist->GetRenderTargetAttachment() == att)
                return(handles[i]);
        }

        return(TextureHandle());
    }

    TextureHandle TextureAssetTable::GetOrCreateRenderTarget(const OSString &target, const OSString &attachment)
    {
        if (target.IsEmpty())
        {
            MLogErrorF(SceneModule,"[TextureAssetTable] GetOrCreateRenderTargetAsset 收到空 RenderTarget 名");
            return(TextureHandle());
        }

        const OSString &att=attachment.IsEmpty()?OSString(kTextureURIAttachmentColor):attachment;

        const TextureHandle exist=FindRenderTarget(target, att);

        if (exist.IsValid())
            return(exist);

        TextureAsset *asset=new TextureAsset(owner);

        if (!asset->SetupFromRenderTarget(target, att))
        {
            delete asset;
            return(TextureHandle());
        }

        // 句柄可能先于 RT 创建（材质装配期引用了一个还没建的 RT）。若此刻 RT 已存在，
        // 就地取一次附件纹理把它推进 Resident，这样创建顺序不影响最终结果；
        // 反过来（RT 先建、句柄后建）由 RenderTargetManager::CreateAttachments 负责绑定。
        if (owner && owner->GetGraphicsContext())
        {
            RenderTargetManager *rtm=owner->GetGraphicsContext()->GetRenderTargetManager();

            if (rtm)
            {
                ::hgl::render::vulkan::IRenderTarget *rt=rtm->Find(ToRenderTargetName(target));

                if (rt)
                {
                    ::hgl::render::vulkan::Texture2D *tex=ResolveRenderTargetAttachment(rt, att);

                    if (tex)
                        asset->BindRenderTargetTexture(tex);
                }
            }
        }

        TextureHandle handle;

        if (!RegisterAsset(asset, &handle))
        {
            delete asset;
            return(TextureHandle());
        }

        return(handle);
    }

    TextureHandle TextureAssetTable::WrapTexture(::hgl::render::vulkan::Texture *texture)
    {
        if (!texture)
        {
            MLogErrorF(SceneModule,"[TextureAssetTable] WrapTextureAsset 收到空纹理");
            return(TextureHandle());
        }

        TextureAsset *asset=new TextureAsset(owner);

        if (!asset->SetupFromTexture(texture))
        {
            delete asset;
            return(TextureHandle());
        }

        TextureHandle handle;

        if (!RegisterAsset(asset, &handle))
        {
            delete asset;
            return(TextureHandle());
        }

        return(handle);
    }

    int TextureAssetTable::BindRenderTarget(const OSString &target, ::hgl::render::vulkan::Texture *texture, const OSString &attachment)
    {
        if (target.IsEmpty() || !texture)
            return(0);

        /// 附件名只在指定时过滤；给空串表示「该目标的所有附件都用这张纹理」（仅单附件场景安全）
        const bool filter_by_attachment=!attachment.IsEmpty();

        int count=0;

        for (int i = 0; i < assets.GetCount(); ++i)
        {
            TextureAsset *asset=assets[i];

            if (!asset || !asset->IsRenderTarget())
                continue;

            if (asset->GetRenderTargetName() != target)
                continue;

            if (filter_by_attachment && asset->GetRenderTargetAttachment() != attachment)
                continue;

            if (asset->BindRenderTargetTexture(texture))
                ++count;
        }

        return(count);
    }

    void TextureAssetTable::UnbindRenderTarget(const OSString &target)
    {
        if (target.IsEmpty())
            return;

        for (int i = 0; i < assets.GetCount(); ++i)
        {
            TextureAsset *asset=assets[i];

            if (asset && asset->IsRenderTarget() && asset->GetRenderTargetName() == target)
                asset->UnbindRenderTargetTexture("RenderTarget 已销毁");
        }
    }

    int TextureAssetTable::MarkRenderTargetContentReady(const OSString &target)
    {
        if (target.IsEmpty())
            return(0);

        int count=0;

        for (int i = 0; i < assets.GetCount(); ++i)
        {
            TextureAsset *asset=assets[i];

            if (!asset || !asset->IsRenderTarget())
                continue;

            if (asset->GetRenderTargetName() != target)
                continue;

            if (asset->IsContentReady())
                continue;

            asset->MarkContentReady();

            if (asset->IsContentReady())
                ++count;
        }

        return(count);
    }
}//namespace hgl::scene