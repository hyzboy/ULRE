#pragma once

#include<hgl/mtl/MtlIncludes.h>

/**
 * 材质配方注册表。
 *
 * 表项是**句柄**（`MaterialRecipeAsset`）而不是裸 `MaterialRecipeFileData`：句柄把
 * 「作者写了什么」（规约）、「渲染吃什么」（运行时结果）与「它叫什么、从哪来」
 * （身份）绑在同一个对象上，注册表只维护一张表就能同时回答三个视角。
 *
 * 表拥有句柄，对外一律给裸观察指针（与 `TextureAsset` / `GeometryAsset` 一致）。
 *
 * ── 加载顺序与差量继承 ───────────────────────────────────────────────────
 *
 * `RegisterRecipeSource` 只做「解析 + 建句柄」，随后立刻尝试解析；解析不了（`parent`
 * 指向的配方还没注册）的句柄留在 `Parsed` 态等待。`LoadDirectory` 扫完整个目录后
 * 再补一轮 `ResolvePending`，因此**同一个目录内的父子配方谁先被扫到都无所谓**。
 *
 * 解析永远不动的 `Parsed` 句柄只有两种可能：父配方根本不存在，或父链成环 ——
 * 两者都在收尾时标 `Failed` 并从表里摘掉，与「校验失败就摘掉」的既有语义一致。
 *
 * ── 按需加载（URI/索引取流）─────────────────────────────────────────────
 *
 * `LoadFromStream` 是单资产入口：调用方（`GraphicsContext::FindOrLoadMaterialRecipe`）
 * 从包裹索引定位到**那一个**配方文件取流注册，不再全量扫默认目录。子配方先于父
 * 配方被加载时留在 `Parsed` 态等待，调用方随即按需加载父配方，父注册时触发的
 * `ResolvePending` 会把子推进到 `Ready` —— 因此按需链路**禁止**调用
 * `FinalizePending`（它会把等待中的子配方误判为失败摘除）。
 */

#include <hgl/scene/vulkan/assets/MaterialRecipeAsset.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceRetireBook.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/type/ManagedArray.h>

namespace hgl::scene
{
    class TextureManager;
}


namespace hgl::io
{
    class InputStream;
}

namespace hgl::mtl
{
    class MaterialRecipeRegistry
    {
        ManagedArray<MaterialRecipeAsset> files;

        /// 代际句柄槽表（P2-4）：跨帧引用配方必须持句柄。
        /// 表在 `Clear()` / 摘除失败记录时先让句柄失效，消费方随后解析为 nullptr。
        GenerationalSlotMap<MaterialRecipeTag, MaterialRecipeAsset> slot_map;

        /**
         * 配方身份级退休准入（c41-material-recipe）。
         *
         * 声明序即寿命序：`recipe_graph_` 在 `recipe_book_` 之前 —— 退休簿按引用绑定
         * 依赖图，图必须比簿活得久。配方**没有跨资源依赖边**（见下方「为什么没有
         * 下层依赖边」），因此这张图恒为空边集，它的作用只是提供准入权威
         * （关闭票据 + 依赖普查接口）。
         */
        ResourceDependencyGraph             recipe_graph_;
        ResourceRetireBook<MaterialRecipeTag> recipe_book_;

        /**
         * 配方消费者份额（c41-material-recipe）。
         *
         * 与借用是两回事：借用回答「此刻谁在访问」（描述符写入窗口），份额回答
         * 「谁声明要长期持有」。单资产退休在仍有在世份额时拒绝；最后一份归还时
         * 由钩子重新泊入退休簿，因此拒绝不会让退休永远等不到下一次尝试。
         *
         * 未注入（`nullptr`）⇒ 份额机制未接线，行为与接入前逐字一致。
         */
        ResourceHolderRegistry<MaterialRecipeTag> *recipe_holders_ = nullptr;

        /// 最后一次绑定的结论：失败则退休受理一律 fail-closed（没有准入权威）。
        bool                                 recipe_book_bound_ = false;


        bool ResolveAndValidate(MaterialRecipeAsset &asset,
                                hgl::scene::TextureManager *texture_manager);

        /// 单份 `Parsed` 句柄就绪后走完「合并父配方 → 重建配方 → 契约校验」
        /// @return `1` = 已就绪，`0` = 父配方还没就绪（保留待下轮），`-1` = 失败
        int ResolveOne(MaterialRecipeAsset &asset,
                       hgl::scene::TextureManager *texture_manager);

        /**
         * 多轮推进：每轮把「父已 `Ready`」的 `Parsed` 句柄解析掉，直到本轮无进展。
         *
         * 为什么用多轮而不是拓扑排序：父配方可能在任何时候被注册（内存注册、
         * 目录里文件名排序在后），而配方数量是个位数到几十，反复扫表比维护
         * 依赖图便宜得多，也不需要在注册时就知道谁依赖谁。
         *
         * @return 本轮新就绪的句柄数
         */
        int ResolvePending(hgl::scene::TextureManager *texture_manager);

        /// 父链上是否存在环（诊断用；只对已解析不动的 `Parsed` 句柄调用）
        bool HasParentCycle(const MaterialRecipeAsset &asset) const;

        /// 撤销「没有退休意图」的最后归还占位（见 `SetHolders` 的说明）。
        void ReconcileLastReturns();

        /// 退休执行器：无份额且无借用时物理销毁一次；否则保留等待。
        static RetireExecuteStatus OnExecuteRetirement(void *owner,
                                                      MaterialRecipeHandle handle,
                                                      void *user);

        /// 从拥有型 `files` 摘掉该载荷（不 delete），使物理销毁责任唯一。
        void DetachFromFiles(MaterialRecipeAsset *asset);

        /// 把当前已入表身份的句柄拷进 `out`（份额作废需要在身份失效前取句柄）。
        void SnapshotHandles(ValueArray<MaterialRecipeHandle> &out) const
        {
            out.Clear();

            const int count = files.GetCount();

            for (int i = 0; i < count; ++i)
            {
                const MaterialRecipeAsset *asset = files.GetElementPointerAtPosition(i);

                if (!asset)
                    continue;

                const MaterialRecipeHandle handle = slot_map.FindHandle(asset);

                if (handle.IsValid())
                    out.Add(handle);
            }
        }

        /// 让给定身份的份额记录失效。**必须**在这些身份已不可解析之后调用：
        /// 权威仍判其存活时 `Forget` 会拒绝（IdentityAlive）并原样保留。
        void ForgetShares(const ValueArray<MaterialRecipeHandle> &handles) noexcept
        {
            if (!recipe_holders_)
                return;

            for (int i = 0; i < handles.GetCount(); ++i)
                recipe_holders_->Forget(handles[i]);
        }



    public:

        MaterialRecipeRegistry()
        {
            // R1：配方注册表是独立注册域；Handler 与域身份一起构成跨帧身份。
            slot_map.BindDomain(
                GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::MaterialRecipe)));

            // c41：身份级退休需要准入权威。图恒无跨资源边（配方只按**身份**引用纹理，
            // 不持份额 —— 理由见 `SetHolders` 上方），这里绑定失败必须如实记录：
            // 没有权威就不允许受理单资产退休（fail-closed）。
            recipe_book_bound_ = recipe_book_.Bind(recipe_graph_);

            if (!recipe_book_bound_)
                MLogErrorF(ECSCore,"[MaterialRecipeRegistry] 退休簿依赖图寿命信标绑定失败：单资产退休受理将 fail-closed（Clear()/关闭路径不受影响）");
        }

        /// R1：owner 消失后，旧 MaterialRecipeHandle 必须确定地解析失败。
        ~MaterialRecipeRegistry()
        {
            // 遥测：注销发布者，必须在槽表销毁前完成（账本登记的是槽表地址）。
            GetResourceTelemetryLedger().Unpublish(this);

            // 先做「关闭 + 载荷移交」：借用中的资产按 fail-closed 保留（宁可关停期泄漏，
            // 也不在借用方仍持有指针时销毁），其余在此精确销毁。
            CloseAll();
            files.Clear();
            slot_map.CloseDomain();
        }

        MaterialRecipeRegistry(const MaterialRecipeRegistry &) = delete;
        MaterialRecipeRegistry &operator=(const MaterialRecipeRegistry &) = delete;

        /**
         * 收尾：把仍然悬在 `Parsed` 的句柄判定为失败（父配方不存在 / 父链成环）
         * 并摘掉，与「校验失败就摘掉」的既有语义一致。
         *
         * `LoadDirectory` 在扫完目录后自动调用。连续多次 `LoadFile` 的调用方
         * 应在最后自己调一次 —— 因为子配方可能先于父配方被加载。
         *
         * @return 被判定失败并摘掉的句柄数
         */
        int FinalizePending();
        bool LoadFile(const OSString &path,
                      hgl::scene::TextureManager *texture_manager);

        /**
         * 从**任意输入流**按需加载单个配方（URI/索引取流的落地入口）。
         *
         * 与 `LoadFile` 的区别：字节来源由调用方决定（`OpenAssetInputStream`、
         * 包裹索引 `AssetSource::Open`、内存流皆可），本方法只负责读满、解析、
         * 注册 —— 不扫目录、不调 `FinalizePending`（按需加载是单资产语义，
         * 父子推进靠后续父配方注册时的 `ResolvePending` 自愈）。
         *
         * @param stream          取到即消费的输入流；**调用方负责 delete**
         * @param label           诊断与来源标签（通常写资产 URI 文本）
         * @param texture_manager 纹理槽句柄落点
         * @param out_recipe_name 成功注册时回填配方名（重名失败时回填**已存在**
         *                        的名字）；调用方用它做 URI→名字 缓存
         * @return 解析+注册成功返回 true（父未就绪时仍为 true，句柄留在 `Parsed`）
         */
        bool LoadFromStream(hgl::io::InputStream *stream,
                            const os_char *label,
                            hgl::scene::TextureManager *texture_manager,
                            AnsiString *out_recipe_name = nullptr);
        bool LoadDirectory(const OSString &directory,
                           hgl::scene::TextureManager *texture_manager,
                           int *out_file_count = nullptr,
                           int *out_error_count = nullptr);
        bool RegisterRecipeSource(const os_char *label,
                                  const char *content,
                                  int content_size,
                                  hgl::scene::TextureManager *texture_manager,
                                  AnsiString *out_recipe_name = nullptr);

        /**
         * 提交一份**已解析**的配方（异步链路的落地点）。
         *
         * 与 `RegisterRecipeSource` 的差别只有一处：TOML 解析已经别处做完，本方法
         * 只做「重名检查 → 建句柄 → 多轮继承推进」，因此不含任何 I/O 与文本解析，
         * 是主线程可以逐帧调用的微秒级提交入口。
         *
         * 语义与 `RegisterRecipeSource` 完全一致：父配方未就绪的句柄留在 `Parsed`
         * 等待，校验失败的从表里摘掉并返回 `false`。
         */
        bool RegisterParsedRecipe(const os_char *label,
                                  const MaterialRecipeFileData &data,
                                  MaterialRecipeSpec &&spec,
                                  hgl::scene::TextureManager *texture_manager,
                                  AnsiString *out_recipe_name = nullptr);

        /// 按配方名取运行时结果（既有调用点契约）
        const MaterialRecipe *FindByName(const char *recipe_name) const;

        /// 按配方名取句柄（规约 / 身份 / 就绪度）
        const MaterialRecipeAsset *FindAssetByName(const char *recipe_name) const;

        /// 按来源路径或 `rcp:pack(...):id:...` 取句柄
        const MaterialRecipeAsset *FindAssetByPath(const OSString &path) const;

        /// 按下标取句柄（表遍历用，越界返回 nullptr）
        const MaterialRecipeAsset *GetAssetAt(int index) const { return files.GetElementPointerAtPosition(index); }

        int GetCount() const { return files.GetCount(); }

        // ── 代际句柄（P2-4）──────────────────────────────────────────────
        //
        // `PrimitiveVariant` 跨帧持有 `const MaterialRecipe*`；本表 `Clear()` 或摘除
        // 失败记录时那个指针就悬空。句柄在失效后解析为 nullptr，消费方 fail-closed。

        /// 配方借用（rh4-recipe-consumers）：借用期内即使 `Clear()`/关闭，载荷也推迟到
        /// 归还后才销毁，借用方手里的指针在整个租约期内恒有效。
        using MaterialRecipeBorrow = ResourceBorrow<MaterialRecipeTag,MaterialRecipeAsset>;
        using RecipeSlotMap        = GenerationalSlotMap<MaterialRecipeTag,MaterialRecipeAsset>;

        /// 生产借用入口：跨帧/跨调用的消费方用这个，而不是 `Resolve()`。
        MaterialRecipeBorrow Borrow(const MaterialRecipeHandle handle)
        {
            return MaterialRecipeBorrow::Borrow(slot_map, handle);
        }

        /// 句柄 → 配方资产；失效（已 Clear / 已摘除 / 非本表）返回 nullptr。
        ///
        /// **诊断用途**：内部走 `PeekForDiagnostics`（计入 unleased_peek）。需要跨调用
        /// 保活的消费方必须用 `Borrow()`，否则关闭/清理会让返回值悬空。
        MaterialRecipeAsset *Resolve(const MaterialRecipeHandle handle)
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        const MaterialRecipeAsset *Resolve(const MaterialRecipeHandle handle) const
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        /// 配方资产 → 句柄；不在表中返回无效句柄。
        MaterialRecipeHandle HandleOf(const MaterialRecipeAsset *asset) const
        {
            return slot_map.FindHandle(asset);
        }

        /// 运行时配方指针 → 句柄（装配期为一次性反查，线性扫描）
        MaterialRecipeHandle HandleOfRecipe(const MaterialRecipe *recipe) const
        {
            if (!recipe)
                return MaterialRecipeHandle();

            for (int i = 0; i < files.GetCount(); ++i)
            {
                const MaterialRecipeAsset *asset = files.GetElementPointerAtPosition(i);
                if (asset && &asset->GetRecipe() == recipe)
                    return slot_map.FindHandle(asset);
            }

            return MaterialRecipeHandle();
        }

        GenerationalSlotMap<MaterialRecipeTag, MaterialRecipeAsset>::Stats GetHandleStats() const
        {
            return slot_map.GetStats();
        }

        // ── 身份级退休与消费者份额（c41-material-recipe）────────────────────────
        //
        // 接入前本表只有两个出口：`Clear()`（清表重置）与析构里的 `CloseAll()`。
        // 两者都是**整表**语义 ⇒ 运行期「淘汰一份配方」只能整表重来。这里补的是
        // 单资产退休的准入权威，与 `FontSourceCache` / `BufferManager` 同一形状。
        //
        // ⚠ **为什么没有「与 TextureAssetTag 的下层依赖边」**（记录以免后来者误加）：
        // 配方的纹理绑定存的是 `TextureHandle`（身份），**按设计不驻留** ——
        // `MaterialRecipeAsset::AreTexturesResident()` 与 `TextureStreamingSystem`
        // 共同保证「句柄在、纹理可被驱逐后再加载」。若在这里给纹理加份额，
        // 就会把每条配方引用过的纹理全部钉死在显存里，直接破坏异步流送与驱逐。
        // 因此这一层的关系是**身份引用**，不是份额。

        /// 注入份额注册表（非拥有）。重复调用幂等。
        ///
        /// **刻意不安装最后归还钩子**：归零不代表管理侧决定销毁。配方退休只能由
        /// `RequestRelease()` 显式发起；归零占位由 `ReconcileLastReturns()` 在
        /// 无退休意图时撤销。
        ///
        /// **生产接线结论（R2-c）**：引擎里面向配方的跨帧引用是**结构身份引用**，
        /// 不是外部消费者份额——
        ///   · `PrimitiveAsset::recipe_handle` 持有身份，使用时经 `Resolve()` 解析，
        ///     解析失败即 fail-closed（不拿裸指针）；
        ///   · 配方→纹理是身份引用，加份额会把纹理钉死在显存、破坏流式驱逐；
        ///   · 材质绑定表在解绑时显式 `RequestRelease()`，由它承担"管理侧决定销毁"。
        ///
        /// 因此生产代码**不注入** holder，`AcquireShare()` 恒 fail-closed（返回 false），
        /// 而不是"返回成功却没有保护"。若将来出现真正的跨世界外部消费者，必须为它
        /// 单独注入 holder 并成对 `AcquireShare`/归还，不得复用结构引用充当份额。
        void SetHolders(ResourceHolderRegistry<MaterialRecipeTag> *holders) noexcept
        {
            recipe_holders_ = holders;
        }

        /// 该句柄当前是否仍有在世份额（未注入注册表 ⇒ false）。
        bool HasShares(const MaterialRecipeHandle handle) const noexcept
        {
            return recipe_holders_ && handle.IsValid() && recipe_holders_->HasAny(handle);
        }

        /// 在世消费者份额总数（未注入注册表 ⇒ 0）。
        uint32 LiveShareCount() const noexcept
        {
            return recipe_holders_ ? recipe_holders_->LiveShareCount() : 0u;
        }

        /// 发行一份份额；未注入注册表 / 句柄不可解析 / 已进入退休 ⇒ 失败（fail-closed）。
        bool AcquireShare(const MaterialRecipeHandle handle,
                          ResourceHolderShare<MaterialRecipeTag> &out_share)
        {
            if (!recipe_holders_ || !handle.IsValid() || IsClosing(handle))
                return false;

            if (!slot_map.IsAlive(handle))
                return false;

            // 上一次最后归还留下的占位：没有退休意图 ⇒ 撤销后重新发行；
            // 有退休意图 ⇒ 绝不撤销（撤销会复活已闭入的身份）。
            if (recipe_holders_->HasPendingReturn(handle))
            {
                if (IsClosing(handle))
                    return false;

                recipe_holders_->WithdrawPendingReturn(handle);
            }

            return recipe_holders_->Acquire(handle, out_share) == HolderAcquireStatus::Ok;
        }

        /// 该身份是否已进入退休（准入已关闭、等待执行）。
        bool IsClosing(const MaterialRecipeHandle handle) const noexcept
        {
            return handle.IsValid() && recipe_book_.IsClosing(handle);
        }

        /// 待退休记录数（诊断/关闭报告用）。
        uint32 PendingRetirementCount() const noexcept
        {
            return recipe_book_.PendingCount();
        }

        /**
         * 受理一次单资产退休请求。
         *
         * 与 `Clear()` 的分工：`Clear()` 是整表重置（不问单条证据）；本入口是单条
         * 退休，受理后立刻关闭该身份的准入（新份额/新依赖被拒），并把记录交给退休簿。
         * 执行仍由 `PumpRetirement()` 推进 —— 不在这里同步销毁，避免在份额/借用的
         * 归还调用栈里重入。
         */
        RetireAcceptStatus RequestRelease(const MaterialRecipeHandle handle)
        {
            if (!handle.IsValid() || !slot_map.IsAlive(handle))
                return RetireAcceptStatus::RejectedInvalid;

            // 没有准入权威（图绑定失败）⇒ 受理等于「不关准入就摘身份」，一律拒绝。
            if (!recipe_book_bound_)
                return RetireAcceptStatus::RejectedUnavailable;

            return recipe_book_.Request(handle);
        }

        /// 泵动退休簿：执行仍在世且无份额/无借用的记录。返回本次真正退休的条数。
        uint32 PumpRetirement()
        {
            // R3-b：拥有者线程的常规收敛点——先排空跨线程归还，再清已失效身份的
            // 占位（否则占位计入容量，长期运行后新份额会被容量拒掉）。
            if (recipe_holders_)
            {
                recipe_holders_->DrainOrphans();
                recipe_holders_->ReapStalePendingReturns();
            }

            ReconcileLastReturns();

            if (recipe_book_.PendingCount() == 0)
                return 0;

            return recipe_book_.Pump(this, &OnExecuteRetirement);

            // 注：推迟销毁的载荷由槽表扣留，归还后由 `DrainDeferredDestroy()` 收割。
        }


        /**
         * 清理全表（rh4-recipe-consumers）。
         *
         * 顺序与所有权都必须精确：
         * 1. 先从**拥有型** `files` 摘掉引用（不 delete），否则紧接着的移交会变成双份所有权；
         * 2. `TryCloseAndTakeAlive` 一次完成「身份全部失效 + 无借用载荷移交」
         *    （不能用 `InvalidateAll` + `files.Clear()`：前者丢掉载荷指针，后者无视借用，
         *    仍被借用的资产会被提前销毁）；
         * 3. 移交出来的载荷在此销毁；借用中的留在推迟表，归还后由
         *    `DrainDeferredDestroy()` 收割；域关闭时仍被借用的按 fail-closed 保留。
         *
         * 若仍有借用，身份依然全部失效（调用方再解析必然失败），但物理销毁推迟 ——
         * 调用方拿到的是「关不掉」的可判定结论，而不是被偷偷 UAF。
         */
        RecipeSlotMap::CloseResult CloseAll(RecipeSlotMap::CloseBlockers *out_blockers = nullptr)
        {
            // c41：份额作废必须发生在「身份已死」**之后** —— `Forget` 要由权威确认身份
            // 不再存活才会受理（否则返回 IdentityAlive 并原样保留）。因此先快照句柄，
            // 再断开所有权，等 `TryCloseAndTakeAlive` 让身份全部失效后才逐条作废。
            ValueArray<MaterialRecipeHandle> share_handles;
            SnapshotHandles(share_handles);

            // 与 Clear() 同纪律：一次性断开全部所有权（不 delete）。
            // 不能固定 count 前向逐条 DetachByValue —— 它 erase 左移会跳项，
            // 残留条目随后被移交销毁，析构 files.Clear() 再删一次（双份释放）；
            // 残留条目若仍被借用，则会被 files.Clear() 提前销毁（借用方 UAF）。
            files.DetachAllElements();

            ValueArray<MaterialRecipeAsset *> handed;

            const RecipeSlotMap::CloseResult result =
                slot_map.TryCloseAndTakeAlive(handed, nullptr, out_blockers);

            ForgetShares(share_handles);

            for (int i = 0; i < handed.GetCount(); ++i)
                delete handed[i];

            // 借用已归还的推迟载荷
            DrainDeferredDestroy();

            return result;
        }

        /// 取走「借用已归还」的推迟载荷并销毁（帧边界/关闭后调用）
        void DrainDeferredDestroy()
        {
            ValueArray<MaterialRecipeAsset *> pending;
            slot_map.TakePendingReleased(pending);

            for (int i = 0; i < pending.GetCount(); ++i)
                delete pending[i];
        }

        /**
         * 清表重置（rh-p2-4）：失效全部旧身份、销毁无借用载荷，但**保持域 admitted**，
         * 使后续同名重建（R3）与异步在途落地（R6）能登记新世代句柄。
         *
         * 与析构路径 `CloseAll()` 的本质区别：绝不调用 `TryCloseAndTakeAlive` /
         * `CloseDomain`（它们 `BeginClose→MarkClosed`，令再登记永久 `NotAdmitted`）。
         * 这里逐条 `ReleaseSlot` 三态分流 + `InvalidateAll` 兜底 + `DrainDeferredDestroy`
         * 收割，与 `ModelAssetRegistry::Clear()` 同口径。
         *
         * 所有权：`files` 是拥有型数组。先快照指针再 `DetachAll`（仅断开、不 delete）
         * 摘掉全部所有权，避免「delete 与 files.Clear() 双份销毁」；再按三态结论决定
         * 是否物理销毁。借用中的载荷由槽表扣留、归还后收割，绝不提前 delete。
         */
        bool Clear()
        {
            // R2-b：整体清理不得绕过单条退休的份额门。仍有消费者在世 ⇒ 原样保留。
            const uint32 live_shares = LiveShareCount();

            if (live_shares != 0)
            {
                MLogErrorF(ECSCore,"[MaterialRecipeRegistry] Clear 被拒绝：仍有 {} 份配方消费者份额在世（保留配方，待归还后重试）", live_shares);
                return(false);
            }

            // DetachByValue 会 erase 元素，前向逐条摘会跳项；故先快照再整体 DetachAll。
            ValueArray<MaterialRecipeAsset *> snapshot;
            const int count = files.GetCount();
            for (int i = 0; i < count; ++i)
                snapshot.Add(files.GetElementPointerAtPosition(i));

            // c41：份额作废要等身份失效之后才受理（见 CloseAll 的说明），先快照句柄。
            ValueArray<MaterialRecipeHandle> share_handles;
            SnapshotHandles(share_handles);

            files.DetachAllElements();

            for (int i = 0; i < snapshot.GetCount(); ++i)
            {
                MaterialRecipeAsset *asset = snapshot[i];
                if (!asset)
                    continue;

                const MaterialRecipeHandle handle = slot_map.FindHandle(asset);
                if (!handle.IsValid())
                {   // 从未入表：所有权从未移交槽表，直接销毁。
                    delete asset;
                    continue;
                }

                MaterialRecipeAsset *handed_back = nullptr;
                const RecipeSlotMap::ReleaseResult identity = slot_map.ReleaseSlot(handle, handed_back);

                if (RecipeSlotMap::ReleaseResult::Released == identity)
                {   // 身份失效、载荷交还、无借用：销毁安全。
                    delete asset;
                    continue;
                }

                if (RecipeSlotMap::ReleaseResult::DeferredUses == identity)
                {   // 载荷被槽表扣留，最后一次借用归还时进入推迟表，由
                    // DrainDeferredDestroy 收割；此处 delete 会砸在借用者手上（UAF）。
                    continue;
                }

                // Failed：身份/容量未能变更，载荷仍 Alive、所有权不变。已从 files 摘出，
                // 必须在此明确处置，否则下面 InvalidateAll 会丢弃无借用槽位的指针。
                if (slot_map.BorrowCountOf(handle) == 0)
                    delete asset;   // 无借用：InvalidateAll 随后只清指针、不解引用，安全。
                // 有借用：留给 InvalidateAll 走 release_pending，归还时收割。
            }

            files.Clear();      // 已 DetachAll，此处只剩空表语义

            // 兜底：在途预留等不在 files 里的槽位同样必须失效。放在按条分流之后，
            // 上面已逐条判定所有权，这里不再产生「谁该销毁」的歧义。
            slot_map.InvalidateAll();

            // c41：身份此时已全部失效 ⇒ 份额记录可以作废了（顺序见 CloseAll 的说明）。
            ForgetShares(share_handles);

            // 收割本次 Clear 之前已归还的扣留载荷（恰好销毁一次）。
            DrainDeferredDestroy();
            return(true);
        }
    };
}
