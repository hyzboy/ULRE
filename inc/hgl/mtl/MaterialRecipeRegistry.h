#pragma once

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

#include <hgl/graph/asset/MaterialRecipeAsset.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/type/ManagedArray.h>

namespace hgl::graph
{
    class TextureManager;
}

namespace hgl::io
{
    class InputStream;
}

namespace hgl::graph::mtl
{
    class MaterialRecipeRegistry
    {
        ManagedArray<MaterialRecipeAsset> files;

        /// 代际句柄槽表（P2-4）：跨帧引用配方必须持句柄。
        /// 表在 `Clear()` / 摘除失败记录时先让句柄失效，消费方随后解析为 nullptr。
        GenerationalSlotMap<MaterialRecipeTag, MaterialRecipeAsset> slot_map;

        bool ResolveAndValidate(MaterialRecipeAsset &asset,
                                hgl::graph::TextureManager *texture_manager);

        /// 单份 `Parsed` 句柄就绪后走完「合并父配方 → 重建配方 → 契约校验」
        /// @return `1` = 已就绪，`0` = 父配方还没就绪（保留待下轮），`-1` = 失败
        int ResolveOne(MaterialRecipeAsset &asset,
                       hgl::graph::TextureManager *texture_manager);

        /**
         * 多轮推进：每轮把「父已 `Ready`」的 `Parsed` 句柄解析掉，直到本轮无进展。
         *
         * 为什么用多轮而不是拓扑排序：父配方可能在任何时候被注册（内存注册、
         * 目录里文件名排序在后），而配方数量是个位数到几十，反复扫表比维护
         * 依赖图便宜得多，也不需要在注册时就知道谁依赖谁。
         *
         * @return 本轮新就绪的句柄数
         */
        int ResolvePending(hgl::graph::TextureManager *texture_manager);

        /// 父链上是否存在环（诊断用；只对已解析不动的 `Parsed` 句柄调用）
        bool HasParentCycle(const MaterialRecipeAsset &asset) const;

    public:

        MaterialRecipeRegistry()
        {
            // R1：配方注册表是独立注册域；Handler 与域身份一起构成跨帧身份。
            slot_map.BindDomain(
                GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::MaterialRecipe)));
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
                      hgl::graph::TextureManager *texture_manager);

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
                            hgl::graph::TextureManager *texture_manager,
                            AnsiString *out_recipe_name = nullptr);
        bool LoadDirectory(const OSString &directory,
                           hgl::graph::TextureManager *texture_manager,
                           int *out_file_count = nullptr,
                           int *out_error_count = nullptr);
        bool RegisterRecipeSource(const os_char *label,
                                  const char *content,
                                  int content_size,
                                  hgl::graph::TextureManager *texture_manager,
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
                                  hgl::graph::TextureManager *texture_manager,
                                  AnsiString *out_recipe_name = nullptr);

        /// 按配方名取运行时结果（既有调用点契约）
        const MaterialRecipe *FindByName(const char *recipe_name) const;

        /// 按配方名取句柄（规约 / 身份 / 就绪度）
        const MaterialRecipeAsset *FindAssetByName(const char *recipe_name) const;

        /// 按来源 `.recipe.toml` 路径取句柄（内存注册的配方没有路径，恒不命中）
        const MaterialRecipeAsset *FindAssetByPath(const OSString &path) const;

        /// 按下标取句柄（表遍历用，越界返回 nullptr）
        const MaterialRecipeAsset *GetAssetAt(int index) const { return files.At(index); }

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
                const MaterialRecipeAsset *asset = files.At(i);
                if (asset && &asset->GetRecipe() == recipe)
                    return slot_map.FindHandle(asset);
            }

            return MaterialRecipeHandle();
        }

        GenerationalSlotMap<MaterialRecipeTag, MaterialRecipeAsset>::Stats GetHandleStats() const
        {
            return slot_map.GetStats();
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
            // 与 Clear() 同纪律：一次性断开全部所有权（不 delete）。
            // 不能固定 count 前向逐条 DetachByValue —— 它 erase 左移会跳项，
            // 残留条目随后被移交销毁，析构 files.Clear() 再删一次（双份释放）；
            // 残留条目若仍被借用，则会被 files.Clear() 提前销毁（借用方 UAF）。
            files.DetachAll();

            ValueArray<MaterialRecipeAsset *> handed;

            const RecipeSlotMap::CloseResult result =
                slot_map.TryCloseAndTakeAlive(handed, nullptr, out_blockers);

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
        void Clear()
        {
            // DetachByValue 会 erase 元素，前向逐条摘会跳项；故先快照再整体 DetachAll。
            ValueArray<MaterialRecipeAsset *> snapshot;
            const int count = files.GetCount();
            for (int i = 0; i < count; ++i)
                snapshot.Add(files.At(i));

            files.DetachAll();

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

            // 收割本次 Clear 之前已归还的扣留载荷（恰好销毁一次）。
            DrainDeferredDestroy();
        }
    };
}
