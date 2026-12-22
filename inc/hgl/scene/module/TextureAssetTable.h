#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/scene/vulkan/assets/TextureAsset.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/core/ResourceHolderRights.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/core/ResourceTelemetryLedger.h>
#include<hgl/render/vulkan/ResourceRetirementRing.h>
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/UnorderedMap.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class TextureManager;

    struct TextureArraySpec;

    /**
     * 纹理句柄表（`TextureManager` 私有）：**资产查找与 RenderTarget 绑定**域。
     *
     * 与底层纹理创建 / 上传彻底分开：本类不碰 VkImage、不建纹理、不提交 DMA，
     * 只维护「谁引用哪个文件 / 哪个 RT 附件」这张句柄表与去重规则。
     *
     * 三条去重口径（各自一份判据，互不混用）：
     * - **文件**：`MakeLoadedFileKey(path)` + `kind` + `auto_mipmaps`；
     * - **纹理数组**：规范化后的 URI 文本；
     * - **RenderTarget**：`(target, attachment)`，附件名缺省为 color。
     *
     * 线性扫描是有意选择：句柄只在材质装配期创建，规模几十到几百；换哈希表还要为
     * `OSString` 造一套哈希，收益不成比例。
     *
     * 所有权：句柄由本表**独占**拥有（裸指针 + 显式 delete）。`TextureManager` 必须比任何
     * 持有句柄观察指针的消费者活得久。
     *
     * T1 契约（消费方必须遵守）：
     * - 观察指针只可读取，**不得** `AddRef`/`Release` 壳体来延长寿命 —— 生命周期由表决定；
     * - **不得** `delete` 壳体，也不得把它交给任何智能指针托管；
     * - 需要跨帧持有的，一律持有 `TextureHandle` 并按句柄解析结果 fail-closed；
     * - 在途判据是 `TextureAsset::IsAsyncRequested()`：为真表示仍有一次读盘/上传回调
     *   会回到这枚壳体（`GpuUploadQueue` 的 `user_data` 就是裸壳体指针，回调内不再
     *   二次解析），此时任何路径都不得销毁它。
     *
     * T2 契约（生产入口句柄化）：5 个工厂/查询入口一律返回 `TextureHandle`，
     * 遍历整表只能走 `SnapshotHandles()`；`GetAssets()` 只保留给表内诊断与用例。
     */
    class TextureAssetTable
    {
    private:
        /// 非拥有回指：句柄构造需要它，且句柄的同步/异步加载要经它取纹理管理器接口
        TextureManager *owner = nullptr;

        ValueArray<TextureAsset *> assets;

        /**
         * T2 契约：与 `assets` **严格同序同长**的句柄数组。
         *
         * 存在的理由有两个：
         * - 工厂命中已有资产时，要按扫描到的下标 O(1) 取回句柄。改走
         *   `HandleOf()` 是 `FindHandle` 的线性扫描，等于把每次命中翻成两遍扫描；
         * - 句柄必须在登记点从 `tx.Commit()` 直接拿住 —— 事后再反查就只是这个代价问题，
         *   但「拿不住」是真的没有别的入口（槽表不提供枚举）。
         *
         * 维护点只有两处：`RegisterAsset` 追加、`ReleaseAll` 与 `assets` 同步压缩。
         * 不做反查、不做去重，任何一处与 `assets` 失配都是缺陷。
         */
        ValueArray<TextureHandle> handles;

    public:
        explicit TextureAssetTable(TextureManager *manager)
            : owner(manager),
              texture_retire_ring_(slot_map, texture_retirement_, false)
        {
            // R1：本表是一个**独立的注册域**。同类型的两张表（或表销毁后重建）
            // 必须得到不同身份，否则跨表旧句柄会静默命中新表的对象。
            slot_map.BindDomain(
                GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));
        }

        /**
         * 析构即关闭域：owner 消失后，任何仍被别处持有的 TextureHandle 都必须
         * 确定地解析失败（而不是读到旧表的槽位内存）。
         */
        ~TextureAssetTable()
        {
            // 遥测：注销发布者，必须在槽表销毁前完成（账本登记的是槽表地址）。
            GetResourceTelemetryLedger().Unpublish(this);

            slot_map.CloseDomain();
        }

        TextureAssetTable(const TextureAssetTable &) = delete;
        TextureAssetTable &operator=(const TextureAssetTable &) = delete;

        /// 全部句柄（裸指针）只读视图：仅供表内诊断与用例使用。
        /// 需要跨帧持有的消费方请改取句柄 —— 见 `SnapshotHandles`。
        const ValueArray<TextureAsset *> &GetAssets() const { return assets; }

        /// T2：在表资产数量（等价于 `GetAssets().GetCount()`，避免外露容器）
        int GetAssetCount() const { return assets.GetCount(); }

        /**
         * T2：把当前全部句柄拷入调用方缓冲（复用缓冲可避免逐帧分配），返回句柄数。
         *
         * 这是生产代码唯一允许的「遍历整表」入口：返回的是句柄而不是裸指针，
         * 调用方用 `ResolveAsset()` 取临时借用，指针不外存。
         */
        int SnapshotHandles(ValueArray<TextureHandle> &out) const
        {
            out.Clear();

            for (int i = 0; i < handles.GetCount(); ++i)
                out.Add(handles[i]);

            return out.GetCount();
        }

        /**
         * 由 Texture **本体**反查拥有它的资产句柄（只读、有界遍历整表）。
         * 本体为空 / 不在表中 ⇒ 无效句柄。
         *
         * 用途：生产侧唯一的纹理卸载入口是 `TextureManager::Destory(Texture*)`，它拿到
         * 的是本体而不是句柄。没有这个反查，壳体表就只能靠 `ReleaseAll()` 整体关闭，
         * 运行期「只增不减」。反查只读，不改任何状态。
         */
        TextureHandle FindHandleByTexture(const ::hgl::render::vulkan::Texture *tex) const
        {
            if (!tex)
                return TextureHandle();

            const int count = assets.GetCount() < handles.GetCount() ? assets.GetCount() : handles.GetCount();

            for (int i = 0; i < count; ++i)
                if (assets[i] && assets[i]->GetTexture() == tex)
                    return handles[i];

            return TextureHandle();
        }

        /// 资源身份（`texfile:`/`rtex:`/`texarray:`/`texid:` 等）→ 句柄。
        /// 索引只覆盖当前可解析的活资产；句柄失效/已退休后查询返回无效句柄。
        TextureHandle FindHandleByResourceId(const U8String &resource_id) const;

        /**
         * 释放全部句柄：先让全部身份失效，再逐个 `Release` + delete；**在途**
         * （`IsAsyncRequested()`）的壳体例外 —— 只保留不销毁，等它在途解除后的下一次
         * 调用回收，并记一条 warning。
         *
         * 两条顺序都不可换：
         * - 身份失效必须先于销毁，否则出现"句柄有效、对象已没"的窗口；
         * - 不得销毁在途壳体，否则尚未回来的读盘/上传回调会踩在已释放内存上
         *   （上传任务的 `user_data` 就是壳体裸指针）。
         *
         * 表独占销毁路径里的 `Release()` 是"归还引用"的收尾步骤，不是给消费方用的。
         * 在途壳体跳过 `Release()`：那会抹掉 `async_requested`，让回调误判为已就绪。
         */
        void ReleaseAll();

        // ── rh7-texture-retire：逐资产 GPU 在飞保活退役 ──────────────────────
        //
        // 本表此前**只增不减**：唯一的释放入口 `ReleaseAll()` 是整体关闭语义，
        // 「重载同 URI」既不替换旧句柄也不摘除旧条目。这里补的是**单资产**退役：
        // 凭据化受理 → 身份立即失效 → 壳体经退役队列在 GPU 证明完成后才销毁。
        //
        // 与 `ReleaseAll()` 的关系：两者互不替代。已退役壳体在受理时即从
        // `assets`/`handles` 摘除，因此后续的 `ReleaseAll()` 天然不会二次 delete。
        //
        // 拒绝条件（任一成立即返回 false，且**不改变任何状态**）：
        //   - 句柄无效 / 已失效（`RejectedStale`）；
        //   - 无有效 GPU 提交凭据（`RejectedNoToken`，fail-closed）；
        //   - 资产仍在途（`IsAsyncRequested()`）—— 上传回调还会按 request_id 回表；
        //   - 仍有借用未归还（`BorrowCountOf > 0`）—— 调用方归还后重试。
        bool RetireTextureAsset(TextureHandle handle, const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                const char *reason = nullptr);
        bool RetireTextureAssetOnQuiesce(TextureHandle handle, bool quiesce_proven,
                                         const char *reason = nullptr);

        /**
         * 泵动退役队列：只有预言机判定 `Complete` 的载荷才被销毁。
         *
         * 必须走 `PumpEnqueued` 而不是 `Pump`：本表存在独立的 CPU 收割者
         * （`ReleaseAll()`），`Pump` 会经 `AssociateDeferredReleases` 吞下整个
         * `pending_released`，无匹配 waiting 者只记 `orphan_kept` ⇒ 永久泄漏。
         */
        int PumpTextureRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);

        uint32 PendingTextureRetirementCount() const { return texture_retire_ring_.PendingRetirementCount(); }

        ::hgl::render::vulkan::DeferredRetirementQueue::Stats GetTextureRetirementStats() const { return texture_retirement_.GetStats(); }

        // ── 文件句柄（按文件去重；`rt:` / 数组 URI 会转到对应分支） ──
        //
        // T2：表侧工厂一律以 `TextureHandle` 交付，失败返回**无效句柄**。
        // 需要指针的消费方只能紧接着 `ResolveAsset()` 取临时借用，不得把指针存下来
        // —— 否则「注册即拿到裸指针」又把所有权边界打穿了。
        TextureHandle CreateFromFilename(const OSString &filename, bool auto_mipmaps = false);

        TextureHandle CreateMipStreamingFromFilename(const OSString &filename,const TextureMipPolicy &policy);

        // ── 纹理数组句柄（按规范化 URI 去重；装配在创建期同步完成） ──
        TextureHandle GetOrCreateTextureArray(const TextureURI &uri);

        // ── RenderTarget 句柄（按 target+attachment 去重） ──
        TextureHandle FindRenderTarget(const OSString &target, const OSString &attachment) const;
        TextureHandle GetOrCreateRenderTarget(const OSString &target, const OSString &attachment);

        /**
         * 把一张已就绪的纹理包装成句柄（**不入文件名去重表**：按一次性句柄处理）。
         * 仍归本表所有。
         */
        TextureHandle WrapTexture(::hgl::render::vulkan::Texture *texture);

        // ── RenderTarget 生命周期通知（写者 = RenderTargetManager） ──

        /// 附件纹理已创建/重建：绑定到所有相关句柄。返回绑定的句柄数。
        int BindRenderTarget(const OSString &target, ::hgl::render::vulkan::Texture *texture, const OSString &attachment);

        /// 附件纹理即将销毁：把所有相关句柄退回 `MetaOnly`
        void UnbindRenderTarget(const OSString &target);

        /**
         * 生产方声明「这个 RenderTarget 的内容已经画出来了」：把该目标下所有句柄的内容
         * 就绪位置位。返回新置位的句柄数（0 = 调用方还没建过句柄，不是错误）。幂等。
         */
        int MarkRenderTargetContentReady(const OSString &target);

        // ── 代际句柄（P2-1）──────────────────────────────────────────────
        //
        // 跨帧持有 `TextureAsset*` 是本类历史上唯一的悬空风险点：句柄表在
        // `ReleaseAll()` 里成批 delete，而组件里那张裸指针不知道。改为持有
        // `TextureHandle`：`ReleaseAll()` 先让全部句柄失效，此后 `ResolveAsset()`
        // 一律返回 nullptr ⇒ 消费方 fail-closed，而不是读已释放内存。

        /// 由句柄解析资产；失效（已释放 / 设备换代 / 非本表）返回 nullptr。
        TextureAsset *ResolveAsset(const TextureHandle handle) const;

        /// 由资产反查句柄；不在表中返回无效句柄。
        ///
        /// 注意：`FindHandle` 是**线性扫描**。表内工厂命中已有资产时请按下标取
        /// `handles[i]`，不要拿本函数在循环里转换（整表遍历会翻成 O(n²)）。
        TextureHandle HandleOf(const TextureAsset *asset) const;

        /// 本表的句柄统计快照（P4-1 遥测会用）
        GenerationalSlotMap<TextureAssetTag, TextureAsset>::Stats GetHandleStats() const;

        // ── 异步读盘请求索引（T3c）────────────────────────────────────────
        //
        // 为什么放在表里：请求号是**资产状态**，而资产身份由本表独占。放在这里才能
        // 让消费者按 request_id **O(1)** 反查句柄、并按在途数判定工作量，而不是每帧
        // 快照整表逐条解析（那是 O(n) 且带一次容器分配）。
        //
        // 一致性：`MarkAsyncRequested` / `ClearAsyncRequest` 走本类（写索引）；
        // 完成/失败路径仍由 `TextureAsset` 自己置位（上传任务持有壳体），因此索引
        // 条目可能变陈旧 —— 查询一律**回表核验**资产仍是同一请求，陈旧项只是占位，
        // 下次 `MarkAsyncRequested` 或 `ReleaseAll` 清掉。

        /// 标记「已提交异步读取」并记录 request_id → 句柄索引；解析失败返回 false
        bool MarkAsyncRequested(TextureHandle handle, uint64_t request_id);

        /// 撤销「已提交」标记（失败或取消），并从索引里摘掉该句柄；解析失败返回 false
        bool ClearAsyncRequest(TextureHandle handle);

        /// 按 request_id 反查仍在途的句柄；陈旧（资产已完成/已失败/已换代）返回无效句柄
        TextureHandle FindHandleByRequest(uint64_t request_id) const;

        /// 在途请求数（回表核验后的真实数量；O(在途数)，不是 O(整表)）
        int GetAsyncRequestCount() const;

        /// T3c：整表句柄的**只读视图**（不拷贝、不分配）。
        /// 逐帧扫描（`TextureStreamingSystem`）用它，避免每帧一份快照容器。
        const ValueArray<TextureHandle> &GetHandles() const { return handles; }

        // ── GPU 上传任务索引（T4）──────────────────────────────────────────
        //
        // 上传任务的 `user_data` 只放管理器（比任何世界都活得久），任务本身只带
        // `task_id`；回调按 id 回表取句柄再借用资产。这样回调**不持裸壳体指针**：
        // `ReleaseAll` 让身份失效后，回调解析失败 ⇒ 直接销毁上传结果，绝不触碰旧对象。

        /// 登记「task_id 这一趟上传要回填哪个句柄」
        bool RegisterUploadTask(uint64_t task_id, TextureHandle handle);

        /// 取走（并注销）task_id 对应的句柄；未登记返回无效句柄
        TextureHandle TakeUploadHandle(uint64_t task_id);

        // ── C03 用途证据门（c03-texture-evidence-gate）────────────────────
        //
        // 纹理的用途证据有**两个互不替代的来源**，取并集才是完整判据：
        //
        //   1. 用途索引（本门的 `HasUnprovenUses`）：渲染目标附件
        //      （`MakeAttachmentResourceIdentity`）、回读、compute 与文本等自持站点。
        //      `Pending` / `Unknown` ⇒ 仍有在飞/不可判定用途，**拒绝**退休。
        //   2. 材质行可达性（`TextureManager::HasLiveMaterialTextureReferences`）：
        //      bindless 材质采样是着色器按材质纹理行号间接寻址，CPU 在录制期无法枚举
        //      一次 draw 采了哪几张图 ⇒ **不可能**登记成命令单元用途（`ResourceUseSet`
        //      的用途槽是编译期内联数组，硬上限 48，真实场景远超此数）。这条路径的
        //      权威证据只能是行本身：只要还有任何材质纹理引用行指着这张图，收走它就是
        //      让在飞提交按行号采到已释放的图像。
        //
        // 因此 `Complete` / `Empty` / `Unindexed` 一律放行，而材质采样由第 2 来源单独
        // 挡住。**不要**在有第 2 来源的前提下再去声明「用途覆盖完整」：那会把
        // 「索引里没有 ⇒ 没被采样」这条不成立的推断写成契约。
        //
        // ⚠ 但也**不要**把 `Unindexed` 收紧成阻塞：级联阴影深度图与天空/IBL 贴图是
        // 把 bindless 句柄直接塞进 push constant / env profile 的，既不进材质行也不进
        // 用途集合，今天只有**所有权寿命**兜底。完整清单与门禁见
        // `TestTextureUseCoverageAudit` 与 `doc/production-evidence-gate-verification.md` §8；
        // 等 `c24c-texture-shares` 给它们装上份额之后才允许收紧。
        using UseIndexProvider = ::hgl::render::vulkan::ResourceUseIndexAccess (*)(void *user);

        /// 注入用途索引来源（非拥有）。provider 为空 ⇒ 关闭本门（接线前行为）。
        ///
        /// 返回**访问租约**而不是裸指针：租约在本次查询期间持有，索引不会被并发
        /// 销毁，也不会因为「先取指针、再加引用」的窗口被关闭穿过。
        void SetUseIndexProvider(void *user, UseIndexProvider provider) noexcept
        {
            use_index_user     = user;
            use_index_provider = provider;
        }

        /// 该纹理是否仍有**已证实的**在飞用途（`Pending`/`Unknown`）。
        bool HasUnprovenUses(const TextureHandle handle) const;

        // ── 资产份额（c24c-texture-shares）──────────────────────────────────
        //
        // 与用途索引 / 材质行可达性**互不替代**的第三条证据：前两者回答「有没有在飞
        // 命令单元/材质行指着它」，份额回答「有没有消费者声明要长期持有它」。
        // 天空/IBL 这类把 bindless 句柄直接塞进 env profile 的站点，只有它查得到。

        /// 注入份额注册表（非拥有；为空 ⇒ 份额机制未接线，门保持接线前行为）。
        void SetHolders(ResourceHolderRegistry<TextureAssetTag> *registry) noexcept
        {
            holders = registry;
        }

        /// 该句柄是否仍有在世份额（无注册表 ⇒ false：不声称有证据）。
        bool HasShares(const TextureHandle handle) const
        {
            return holders && handle.IsValid() && holders->HasAny(handle);
        }

        /// 在世消费者份额总数（无注册表 ⇒ 0）。
        uint32 LiveShareCount() const
        {
            return holders ? holders->LiveShareCount() : 0u;
        }

        /// 发行一份份额；表未接线 / 句柄不可解析 ⇒ 失败（fail-closed）。
        bool AcquireShare(const TextureHandle handle,
                          ResourceHolderShare<TextureAssetTag> &out_share)
        {
            if (!holders || !handle.IsValid() || !ResolveAsset(handle))
                return false;

            // 上一次最后归还留下了待交接占位：纹理的退休意图是「没人用了」（由
            // 凭据簿承接、派发时重新尝试）。身份仍可解析 ⇒ 说明退休并未发生，
            // 新消费者可以重新持有；撤销占位才不会让这张图永久无法再被取用。
            // 真正的退休尝试仍会因 `holders->HasAny()` 而拒绝，不会提前销毁。
            if (holders->HasPendingReturn(handle))
            {
                if (!ResolveAsset(handle))
                    return false;

                holders->WithdrawPendingReturn(handle);
            }

            return holders->Acquire(handle, out_share) == HolderAcquireStatus::Ok;
        }

    private:

        /**
         * 退休准入的**唯一**消费者证据判定（c24e）：身份可解析、无已证实在飞用途、
         * 无异步回调在途、无借用、无消费者份额。
         *
         * 普通退休与静默退休必须共用它 —— 静默只放宽「GPU 完成证据」，绝不放宽
         * 「还有人声明要用它」。材质行可达性由普通路径另行追加（静默点之后不再有
         * 提交能消费行，故该证据在静默路径不再是「未来用途」）。
         */
        bool RetireAdmission(const TextureHandle handle) const;

        /// 份额注册表（非拥有；见 `SetHolders`）。
        ResourceHolderRegistry<TextureAssetTag> *holders = nullptr;

    private:

        /// 摘掉映射到该句柄的全部索引项（同一句柄换 request_id 时用）；
        /// keep_request_id 为本次刚写入的新条目，不得误删（0 = 不保留）
        void EraseRequestOf(TextureHandle handle, uint64_t keep_request_id = 0);

        hgl::UnorderedMap<uint64_t, TextureHandle> async_requests;
        hgl::UnorderedMap<uint64_t, TextureHandle> upload_handles;
        mutable hgl::UnorderedMap<AnsiString, TextureHandle> handle_by_resource_id;

    private:

        /// 统一入表点：维护 `assets`、`handles` 与句柄槽表的一致性（禁止两处各加一次）。
        ///
        /// 两阶段登记（rh2-registry-commit）：身份预留 + 提交全部成功后才入表。
        /// 返回 false ⇒ 资产**没有**入表、也没有拿到句柄，所有权仍在调用方手里，
        /// 调用方必须自行销毁，绝不能返回一个「表里查不到」的资产指针。
        ///
        /// `out_handle` 直接取 `tx.Commit()` 返回的那枚句柄：登记点是唯一能 O(1)
        /// 拿到身份的地方（槽表不提供枚举，`HandleOf()` 是线性扫描）。
        bool RegisterAsset(TextureAsset *asset, TextureHandle *out_handle = nullptr);

        GenerationalSlotMap<TextureAssetTag, TextureAsset> slot_map;

        // rh7-texture-retire：声明序即析构序 —— 环必须先于槽表销毁
        // （环析构只摘登记不销毁载荷，槽表随后才关域）。
        ::hgl::render::vulkan::DeferredRetirementQueue texture_retirement_;
        ::hgl::render::vulkan::ResourceRetirementRing<TextureAssetTag, TextureAsset> texture_retire_ring_;

        /// C03 用途证据门来源（非拥有；为空 ⇒ 门未接线，保持接线前行为）。
        void             *use_index_user     = nullptr;
        UseIndexProvider  use_index_provider = nullptr;

        /// c24d：材质行可达性挡退休的诊断日志只打一次（退休会被逐帧重试，否则刷屏）。
        bool row_reference_block_logged_ = false;
    };
}