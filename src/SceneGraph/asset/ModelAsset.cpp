#include <hgl/graph/asset/ModelAsset.h>
#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/log/Log.h>

DEFINE_LOGGER_MODULE(ModelAssetStream)
USE_MODULE_LOGGER(ModelAssetStream)

namespace hgl::graph
{
    namespace
    {
        ModelAssetRegistry *g_default_model_asset_registry = nullptr;
    }

    const char *GetModelAssetStateName(ModelAssetState state)
    {
        switch (state)
        {
            case ModelAssetState::Unloaded:   return "Unloaded";
            case ModelAssetState::Loading:    return "Loading";
            case ModelAssetState::Assembling: return "Assembling";
            case ModelAssetState::Ready:      return "Ready";
            case ModelAssetState::Failed:     return "Failed";
            default:                          break;
        }

        return "Unknown";
    }

    ModelAsset::ModelAsset(ModelAssetRegistry *owner, const AnsiString &request_uri)
        : registry(owner), uri(request_uri)
    {
    }

    void ModelAsset::ResetProgress()
    {
        plan = ModelLoadPlan();
        stats = Stats();

        child_total = 0;
        child_ready = 0;
        child_failed = 0;

        async_request_id = 0;
        fail_reason = AnsiString();
        pack_path = OSString();

        content.Clear();
    }

    void ModelAsset::RebuildStats()
    {
        stats = Stats();
        stats.total = plan.TotalCount();

        stats.geometry        = plan.CountOf(AssetDepKind::Geometry);
        stats.material        = plan.CountOf(AssetDepKind::Material);
        stats.material_recipe = plan.CountOf(AssetDepKind::MaterialRecipe);
        stats.texture         = plan.CountOf(AssetDepKind::Texture);
        stats.material_data   = plan.CountOf(AssetDepKind::MaterialData);
        stats.embedded_geometry = plan.embedded_geometry_count;

        stats.other = stats.total - stats.geometry - stats.material - stats.material_recipe
                    - stats.texture - stats.material_data;

        child_total = stats.total;
        child_ready = 0;
        child_failed = 0;
    }

    bool ModelAsset::BeginStreaming(uint64 request_id)
    {
        // 已关闭准入 ⇒ 拒绝新派发（c45）：关闭期间的迟到请求不得再开一轮。
        if (closing)
            return false;

        if (state != ModelAssetState::Unloaded)
            return false;

        state = ModelAssetState::Loading;
        async_request_id = request_id;
        ++async_attempt;
        ++request_epoch;                // 本轮派发代次

        return true;
    }

    void ModelAsset::RequestClose()
    {
        if (closing)
            return;

        closing = true;
        async_request_id = 0;
        ++request_epoch;                // 在途回调的 epoch 立即过期
    }

    bool ModelAsset::SetPlan(const ModelLoadPlan &new_plan, const OSString &resolved_path)
    {
        if (closing)
            return false;

        if (state != ModelAssetState::Loading && state != ModelAssetState::Unloaded)
            return state == ModelAssetState::Ready;

        plan = new_plan;
        pack_path = resolved_path;
        RebuildStats();

        if (!plan.acyclic)
            FLogWarning(u8"场景依赖有环，装载顺序不再严格拓扑：%s", uri.c_str());

        state = ModelAssetState::Assembling;

        // R5-b：这里**不再**提交。
        //
        // 旧实现会在空计划（空场景 / 全内嵌几何）时同步调用 `CommitModel()` 并触发
        // `on_ready`，但那一刻解析产物还没写进 `content`。回调若 `RequestClose()`
        // 或销毁流送系统，调用栈返回后仍会继续构建、写已关闭对象、甚至访问已释放的
        // 流。Ready 只能由"内容已构建完成"的一方显式提交
        // （见 `ModelStreamingSystem::AdvanceOne` 的 B-2 段）。
        return false;
    }

    bool ModelAsset::SettleChild(bool ok)
    {
        if (closing)
            return false;

        if (state == ModelAssetState::Ready)
            return true;

        if (state != ModelAssetState::Assembling)
            return false;

        if (GetPendingChildCount() <= 0)
        {
            // 派发出去的落定比登记的子任务还多 —— 上层记账有误，不能继续递减成负数。
            FLogWarning(u8"场景子项落定数超出登记数：%s", uri.c_str());
            return true;
        }

        if (ok)
            ++child_ready;
        else
            ++child_failed;

        return GetPendingChildCount() <= 0;
    }

    bool ModelAsset::SettleAllChildren(int ready_delta, int failed_delta)
    {
        if (closing)
            return false;

        if (state == ModelAssetState::Ready)
            return true;

        if (state != ModelAssetState::Assembling)
            return false;

        if (ready_delta < 0 || failed_delta < 0)
        {
            FLogWarning(u8"场景子项落定增量非法（ready=%d failed=%d）：%s",
                        ready_delta, failed_delta, uri.c_str());
            return false;
        }

        const int pending = GetPendingChildCount();
        int       ok      = ready_delta;
        int       bad     = failed_delta;

        // 汇总口径同样不能把计数推成负数：超出部分说明上层记账有误，截断并告警。
        if (ok + bad > pending)
        {
            FLogWarning(u8"场景子项落定数超出登记数（本帧 ready=%d failed=%d 未落定=%d）：%s",
                        ready_delta, failed_delta, pending, uri.c_str());

            bad = (pending > ok) ? (pending - ok) : 0;
            ok  = (ok < pending) ? ok : pending;
        }

        child_ready  += ok;
        child_failed += bad;

        return GetPendingChildCount() <= 0;
    }

    void ModelAsset::SetChildTotal(int total)
    {
        if (state != ModelAssetState::Assembling)
            return;

        if (child_ready > 0 || child_failed > 0)
        {
            FLogWarning(u8"场景已有子项落定，拒绝改写子项总数：%s", uri.c_str());
            return;
        }

        if (total < 0)
            total = 0;

        child_total = total;
    }

    bool ModelAsset::CommitModel()
    {
        // 已关闭准入 ⇒ 不得再把状态推成 Ready、也不得触发 on_ready（c45）。
        if (closing)
            return false;

        if (state == ModelAssetState::Ready)
            return true;

        if (state != ModelAssetState::Assembling && state != ModelAssetState::Loading)
            return false;

        if (GetPendingChildCount() > 0)
            return false;

        state = ModelAssetState::Ready;
        async_request_id = 0;

        // 子项失败不阻断场景：缺一张纹理应当降级显示，而不是整个场景打不开。
        if (child_failed > 0)
            FLogWarning(u8"场景已就绪，但有 %d/%d 个子项失败：%s",
                        child_failed, child_total, uri.c_str());

        if (on_ready)
            on_ready(this, notify_user);

        return true;
    }

    void ModelAsset::Fail(const char *reason)
    {
        // 关闭期间不再改写状态、不再触发回调（c45：迟到失败不得覆盖关闭决策）。
        if (closing)
            return;

        if (state == ModelAssetState::Failed)
            return;

        state = ModelAssetState::Failed;
        async_request_id = 0;
        fail_reason = reason ? reason : "";

        FLogError(u8"场景装载失败：%s（%s）", uri.c_str(), fail_reason.c_str());

        if (on_failed)
            on_failed(this, fail_reason.c_str(), notify_user);
    }

    void ModelAsset::Reset()
    {
        if (closing)
            return;

        ResetProgress();
        state = ModelAssetState::Unloaded;
    }

    // ── ModelAssetRegistry ────────────────────────────────────────────────

    ModelAssetRegistry::ModelAssetRegistry()
    {
        // 本表是一个**独立的注册域**。同类型的两张表（或表销毁后重建）必须得到
        // 不同身份，否则跨表旧句柄会静默命中新表的对象。
        slot_map.BindDomain(
            GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::ModelAsset)));
    }

    ModelAssetRegistry::~ModelAssetRegistry()
    {
        // 遥测：本表以「无 owner」入口登记，身份就是槽表地址。必须在槽表销毁前
        // 注销 —— 否则帧边界 `RefreshAll()` 会按已释放地址重读。
        GetResourceTelemetryLedger().Unpublish(&slot_map);

        Clear();

        // 保活名单里剩下的载荷：借用比表活得久（归还时表已不在，无人接回），
        // 或移交失败后槽表已丢弃载荷。一律不 delete —— 前者会砸在借用者手上（UAF），
        // 后者无法与「仍被扣留」区分。按 O1 = leak_and_report 计入残留并告警。
        if (deferred_assets.GetCount() > 0)
            FLogError(u8"[ModelAssetRegistry] 析构时仍有 %d 条载荷未接回（借用未归还/移交失败），按泄漏上报",
                      deferred_assets.GetCount());

        // 域随表关闭：表消失后，任何仍被别处持有的 ModelAssetHandle 都必须确定地
        // 解析失败，而不是读到旧表的槽位内存。
        slot_map.CloseDomain();
    }

    ModelAsset *ModelAssetRegistry::FindByURI(const AnsiString &request_uri) const
    {
        if (request_uri.IsEmpty())
            return nullptr;

        for (ModelAsset *asset : assets)
            if (asset && asset->uri == request_uri)
                return asset;

        return nullptr;
    }

    bool ModelAssetRegistry::RegisterAsset(ModelAsset *asset)
    {
        if (!asset)
            return false;

        // 容器容量先备齐：提交之后的入表不允许再分配，否则「身份已发、表里没有」
        // 的窗口会重新出现。
        try
        {
            assets.Reserve(assets.GetCount() + 1);
        }
        catch (...)
        {
            FLogError(u8"[ModelAssetRegistry] 资产表扩容失败，资产未入表");
            return false;
        }

        ResourceRegistryTransaction<ModelAssetTag,ModelAsset> tx;

        if (tx.PrepareUnnamed(slot_map,asset) != RegistryPrepareResult::Ok)
        {
            FLogError(u8"[ModelAssetRegistry] 场景身份预留失败，资产未入表");
            return false;
        }

        if (!tx.Commit().IsValid())
        {
            FLogError(u8"[ModelAssetRegistry] 场景身份提交被否决，资产未入表");
            return false;
        }

        assets.Add(asset);

        GetResourceTelemetryLedger().Publish(slot_map,sizeof(ModelAsset));
        return true;
    }

    void ModelAssetRegistry::DrainDeferredReleases()
    {
        // 槽表只在「最后一次借用归还」之后才把载荷放进 pending_released。
        ValueArray<ModelAsset *> handed_back;
        slot_map.TakePendingReleased(handed_back);

        for (ModelAsset *asset : handed_back)
        {
            if (!asset)
                continue;

            // 从保活名单认领并恰好销毁一次。名单是这些载荷的唯一所有者：
            // 槽表从不 delete 载荷，接回即代表借用已全部归还 ⇒ 销毁安全。
            if (deferred_assets.Remove(asset))
            {
                delete asset;
                continue;
            }

            // 不在保活名单：若它仍在 assets 里，所有权还在那条路径上（Clear 会按
            // 三态结论处置），这里绝不能抢先 delete —— 否则就是双重释放。
            bool still_owned = false;
            for (ModelAsset *listed : assets)
                if (listed == asset)
                {
                    still_owned = true;
                    break;
                }

            if (still_owned)
                continue;

            // 既不在保活名单也不在 assets：本表是它唯一的所有者，且借用已全部归还。
            delete asset;
        }
    }

    ModelAsset *ModelAssetRegistry::Request(const AnsiString &uri)
    {
        if (uri.IsEmpty())
        {
            FLogError(u8"请求场景句柄失败：URI 为空");
            return nullptr;
        }

        // 主线程自然泵点：接回 Clear 之后才归还的借用载荷，长期保活名单有界。
        DrainDeferredReleases();

        if (ModelAsset *found = FindByURI(uri))
            return found;

        ModelAsset *asset = new ModelAsset(this, uri);
        if (!asset)
        {
            FLogError(u8"请求场景句柄失败：内存不足（%s）", uri.c_str());
            return nullptr;
        }

        // 唯一入表点：失败即回滚（未入表、未拿到身份），所有权仍在本函数，直接销毁。
        if (!RegisterAsset(asset))
        {
            delete asset;
            FLogError(u8"请求场景句柄失败：身份登记失败（%s）", uri.c_str());
            return nullptr;
        }

        return asset;
    }

    ModelAssetHandle ModelAssetRegistry::RequestHandle(const AnsiString &uri)
    {
        ModelAsset *asset = Request(uri);
        if (!asset)
            return ModelAssetHandle();

        // 当场折成**本表**身份：请求与取身份同表，句柄天然属于调用方持有的这张表。
        return HandleOf(asset);
    }

    int ModelAssetRegistry::GetPendingCount() const
    {
        int count = 0;

        for (ModelAsset *asset : assets)
            if (asset && asset->NeedsPump())
                ++count;

        return count;
    }

    int ModelAssetRegistry::GetReadyCount() const
    {
        int count = 0;

        for (ModelAsset *asset : assets)
            if (asset && asset->IsReady())
                ++count;

        return count;
    }

    int ModelAssetRegistry::GetFailedCount() const
    {
        int count = 0;

        for (ModelAsset *asset : assets)
            if (asset && asset->HasFailed())
                ++count;

        return count;
    }

    int ModelAssetRegistry::GetChildTaskCount() const
    {
        int count = 0;

        for (ModelAsset *asset : assets)
            if (asset)
                count += asset->GetChildCount();

        return count;
    }

    void ModelAssetRegistry::Clear()
    {
        // 逐条让身份失效并取回三态结论，再按结论分流。顺序不可换：反过来的话，
        // delete 与消费方一次借用之间会出现「句柄仍然有效、对象已没了」的窗口。
        //
        // 为什么不用一次 `InvalidateAll()` 就动手：它只给出聚合结果，**无法分辨哪一条
        // 载荷仍被借用扣留**（扣留的载荷留在槽里，既不交出也不进 pending_released）。
        // 而「借用持有期不得物理销毁」必须按条判定，否则就是 UAF。
        for (ModelAsset *asset : assets)
        {
            if (!asset)
                continue;

            // c45：清表即关闭准入 —— 在途流送的后续回调（读盘完成 / 子项落定 /
            // 提交）必须被拒绝，否则它们会往一张正在消失的资产里写状态。
            asset->RequestClose();

            const ModelAssetHandle handle = slot_map.FindHandle(asset);

            if (!handle.IsValid())
            {   // 从未入表：所有权从未移交，可直接销毁。
                delete asset;
                continue;
            }

            ModelAsset *handed_back = nullptr;
            const hgl::SlotReleaseResult identity = slot_map.ReleaseSlot(handle,handed_back);

            if (hgl::SlotReleaseResult::Released == identity)
            {   // 身份失效且载荷已交还（== handed_back）：无借用，销毁安全。
                delete asset;
                continue;
            }

            // DeferredUses：载荷被槽表扣留，最后一次借用归还时才交出；
            // Failed：身份/容量未能变更，所有权尚未明确交回。
            // 两者都不得在此 delete —— 转入保活名单，由 DrainDeferredReleases 接回销毁；
            // 接不回来的（借用比表活得久 / Failed）随注册器消失，计入残留（O1 = leak_and_report）。
            deferred_assets.Add(asset);
        }

        assets.Clear();

        // 兜底：在途预留等不在 `assets` 里的槽位同样必须失效。放在按条分流之后，
        // 因为上面已经逐条判定过所有权，这里不会再产生「谁该销毁」的歧义。
        slot_map.InvalidateAll();

        // 接回本次 Clear 之前已归还的扣留载荷（恰好销毁一次）。
        DrainDeferredReleases();

        device = nullptr;
        geometry_manager = nullptr;
    }

    // ── 进程内默认句柄表 ──────────────────────────────────────────────────

    void SetDefaultModelAssetRegistry(ModelAssetRegistry *registry)
    {
        g_default_model_asset_registry = registry;
    }

    ModelAssetRegistry *GetDefaultModelAssetRegistry()
    {
        return g_default_model_asset_registry;
    }

    ModelAsset *RequestModelAsset(const AnsiString &uri)
    {
        ModelAssetRegistry *registry = g_default_model_asset_registry;
        if (!registry)
        {
            FLogError(u8"请求场景句柄失败：默认句柄表未登记（设备尚未初始化？）");
            return nullptr;
        }

        return registry->Request(uri);
    }

    ModelAssetHandle RequestModelAssetHandle(const AnsiString &uri)
    {
        ModelAssetRegistry *registry = g_default_model_asset_registry;
        if (!registry)
        {
            FLogError(u8"请求场景句柄失败：默认句柄表未登记（设备尚未初始化？）");
            return ModelAssetHandle();
        }

        ModelAsset *asset = registry->Request(uri);
        if (!asset)
            return ModelAssetHandle();

        // 当场折成身份：调用方不得把这张裸指针存起来跨帧用。
        return registry->HandleOf(asset);
    }
}//namespace hgl::graph
