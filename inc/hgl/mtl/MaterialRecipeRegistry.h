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
#include <hgl/core/ResourceDomain.h>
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

        /// 句柄 → 配方资产；失效（已 Clear / 已摘除 / 非本表）返回 nullptr。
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

        void Clear()
        {
            // 先失效、后销毁：反过来的话，释放与消费方一次 Resolve 之间会留下
            // 「句柄仍有效、对象已没了」的窗口。
            slot_map.InvalidateAll();
            files.Clear();
        }
    };
}
