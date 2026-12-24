#pragma once

#include<hgl/scene/SceneIncludes.h>

/**
 * 环境配置资产表（`env:` URI 的唯一入口）。
 *
 * 为什么要有一张表：环境配置的消费点是 `ecs::EnvironmentSystem::SetupSkyEnvironment()`，
 * 它可能被反复调用（热切换天空、切关卡重复进入）。没有表的话每次都要重新读盘 + 重新
 * 解析 TOML，而且「同一个 `env:@Sky34` 两次调用拿到两份不同的数据」会让缓存判定失效
 * （`SetupSkyEnvironment` 内部对贴图句柄做值比较来决定要不要重建）。
 *
 * URI 语法与其它资产表完全一致（`<type>:<source>:<target>`）：
 *
 * ```
 * env:file:res/env/sky_34.env.toml   落盘文件（source=File）
 * env:@Sky34                         表内名字（source=Builtin，target 以 '@' 开头）
 * res/env/sky_34.env.toml            省略类型段 ⇒ 走本表的 default_type（文件语义）
 * ```
 *
 * 缓存键是**规范化后的路径**（`AssetURI::Normalize`），因此 `res\a.env.toml`、
 * `./res/a.env.toml`、`env:file:res/a.env.toml` 命中同一份资产。
 *
 * 线程约定：主线程（与所有其它资产表一致，内部无锁）。
 */

#include <hgl/asset/AssetURI.h>
#include <hgl/scene/assets/EnvironmentAsset.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceRetireBook.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>

namespace hgl::ecs
{
    class EnvironmentSystem;
}

namespace hgl::scene
{
    /**
     * 环境配置资产表。
     *
     * 解析在这里发生，**句柄只表示「已通过校验的合法环境」**：字段自洽性检查
     * （`schema` 版本、`sh9.bands` 必须是 9 条……）不过就注册失败，原因留给
     * `GetLastError()`。这样下游 `SetupSkyEnvironment(uri)` 不需要再做任何校验，
     * 也不会出现"拿到半个配置"的中间态。
     *
     * ── 身份层（c52-environment）──────────────────────────────────────────────
     *
     * 与 `MaterialDataBlockRegistry` / `MaterialRecipeRegistry` 同一形状：表里存
     * 代际身份，跨帧消费者持 `EnvironmentHandle`；单条淘汰走
     * `ResourceRetireBook<EnvironmentTag>`，多消费者通过
     * `ResourceHolderRegistry<EnvironmentTag>` 声明「我在用」，最后一份归还时把
     * 退休请求重新泊回簿里。
     *
     * 与 `EnvironmentManager` 的**域边界**（不要混）：
     *   本表 = CPU 侧的**参数来源**（`EnvironmentSpec` 文本/二进制，可离线用）；
     *   `EnvironmentManager`（`GraphicsContext` 模块）= GPU 侧的 env profile
     *   （`ambient_env` 参数块、天空贴图句柄）所有者。
     *   两者之间没有份额：本表不认识任何 GPU 资源，删掉一份 `EnvironmentAsset`
     *   不会让任何 profile 失效 —— profile 的输入在 `SetupSkyEnvironment()`
     *   那一次调用里已经拷进 `SkyEnvironmentConfig`。
     */
    class EnvironmentAssetRegistry
    {
    public:

        using EnvironmentBorrow = ResourceBorrow<EnvironmentTag, EnvironmentAsset>;
        using EnvironmentSlotMap = GenerationalSlotMap<EnvironmentTag, EnvironmentAsset>;

    private:

        ManagedArray<EnvironmentAsset>  assets;

        /// 代际身份槽表（c52）。`assets` 是拥有容器，这里只附加身份。
        EnvironmentSlotMap              slot_map;

        /// 退休簿依赖图。环境资产不引用任何别的资产身份（`[ibl]` 里是路径/URI
        /// 文本，装载发生在 `EnvironmentSystem`），因此这张图恒为空边集，
        /// 作用仅是给退休簿提供准入权威。
        ResourceDependencyGraph         identity_graph_;

        /// 身份级退休准入。声明在图之后 ⇒ 逆序析构时图比簿活得久。
        ResourceRetireBook<EnvironmentTag> retire_book_;

        /// 份额注册表（非拥有）。为空 ⇒ 份额机制未接线，行为与接入前一致。
        ResourceHolderRegistry<EnvironmentTag> *holders_ = nullptr;

        /// 退休簿是否绑定成功；失败则单资产退休受理一律 fail-closed。
        bool retire_book_bound_ = false;

        AnsiString                      last_error;     ///<最近一次失败的完整原因

    private:

        /// 字段自洽性检查（跨字段业务规则，元数据层不表达）
        bool Validate(const EnvironmentSpec &spec, AnsiString &out_error) const;

        EnvironmentAsset *Attach(EnvironmentSpec &&spec, const os_char *label);

        /**
         * 撤销「没有退休意图」的最后归还占位。
         *
         * 份额归零只说明「当前没有消费者」，**不说明管理侧决定退休**。自动在归零
         * 时受理退休会让仍被身份引用（`LevelSpec` 名字、诊断快照、即将重新持有）
         * 的资产被销毁。因此归零留下的 `pending_return` 必须在「该身份没有已受理
         * 的退休请求」时撤销，否则这个仍存活、可复用的身份再也拿不到新份额。
         *
         * 反过来说：已有退休请求（`IsClosing`）的身份**不得**撤销 —— 那份占位
         * 正是退休责任，撤销会丢责任。
         */
        void ReconcileLastReturns();

        /// 退休执行器：无份额时物理退休一次；否则保留等待。
        static RetireExecuteStatus OnExecuteRetirement(void *owner, EnvironmentHandle handle,
                                                      void *user);

        /// 从拥有型 `assets` 摘掉该载荷（不 delete），使物理销毁责任唯一。
        void DetachFromAssets(EnvironmentAsset *asset);

        /// 让给定身份的份额记录失效。**必须**在身份已不可解析之后调用。
        void ForgetShares(const ValueArray<EnvironmentHandle> &handles) noexcept;

    public:

        EnvironmentAssetRegistry();
        ~EnvironmentAssetRegistry();

        NO_COPY(EnvironmentAssetRegistry)
        NO_MOVE(EnvironmentAssetRegistry)


    public:     // 装配

        /**
         * 从内存里的 TOML 文本注册一份环境配置。
         *
         * `label` 只用于报错与身份（不会读盘），可以传 `nullptr`。
         * 返回 `nullptr` 表示失败，原因见 `GetLastError()`。
         */
        EnvironmentAsset *RegisterFromToml(const os_char *label, const char *content, const int size);

        /**
         * 从二进制 FlatBuffers 缓冲注册一份环境配置（`.env.fb` / `.env`）。
         *
         * `label` 只用于报错与身份（不会读盘），可以传 `nullptr`。
         * 返回 `nullptr` 表示失败，原因见 `GetLastError()`。
         */
        EnvironmentAsset *RegisterFromFlat(const os_char *label, const uint8 *data, const uint64 size);

        /// 读文件并注册（`.env` / `.env.fb` / `.env.toml`）。返回 `nullptr` 表示失败。
        EnvironmentAsset *LoadFile(const OSString &path);

        /**
         * 扫描目录里所有 `.env.toml` 并注册（不递归）。
         *
         * 存在的理由：`env:@<name>` 只能命中**已注册**的条目，而名字分散在文件里，
         * 没法从 URI 反推路径。想要"按名字引用"就得先有一次目录入口。目录本身
         * 不存在或空目录不算失败（返回 `true`、数量为 0），单文件失败计入
         * `out_error_count` 但不会中断整批。
         */
        bool LoadDirectory(const OSString &directory,
                           int *out_file_count = nullptr,
                           int *out_error_count = nullptr);

    public:     // 查询

        /**
         * URI 门面：解析 → 类型校验 → 名字/路径 → 缓存 → 按需读盘。
         *
         * 类型段不是 `env` 时**明确拒绝**（而不是当路径去读盘）——静默当路径处理会让
         * 「把 `geo:file:x` 传给环境槽」这种拼写错误变成一次莫名其妙的读盘失败。
         */
        EnvironmentAsset *GetOrLoadURI(const OSString &uri);

        EnvironmentAsset *FindByName(const char *name) const;

        EnvironmentAsset *FindAssetByPath(const OSString &path) const;

        EnvironmentAsset *FindByResourceId(const U8String &resource_id) const;

        EnvironmentAsset *GetAssetAt(const int index) const;

        int GetCount() const { return assets.GetCount(); }

        /// 最近一次失败的原因（诊断用，可能为空）
        const AnsiString &GetLastError() const { return last_error; }

        // ── 代际身份 / 借用 / 份额 / 身份级退休（c52-environment）──────────────
        //
        // 既有裸指针入口（`GetOrLoadURI` / `FindByName` / `FindAssetByPath` /
        // `FindByResourceId` / `GetAssetAt`）保留给**同帧诊断、工具与用例**；
        // 生产侧跨帧持有必须改持 `EnvironmentHandle`。
        //
        // 生命周期的两条通道：
        //   · 批关闭 —— `Clear()`（整表，问门只问闸门不问单条证据）；
        //   · 单条淘汰 —— `RequestRelease()` + `PumpRetirement()`。

        /// 生产借用入口：借用期内即使 `Clear()`，载荷也推迟到归还后才销毁。
        EnvironmentBorrow Borrow(const EnvironmentHandle handle)
        {
            return EnvironmentBorrow::Borrow(slot_map, handle);
        }

        /// 身份 → 环境资产；失效返回 nullptr。**诊断用途**。
        EnvironmentAsset *Resolve(const EnvironmentHandle handle)
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        const EnvironmentAsset *Resolve(const EnvironmentHandle handle) const
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        /// 环境资产 → 身份；不在表中返回无效身份。
        EnvironmentHandle HandleOf(const EnvironmentAsset *asset) const
        {
            return slot_map.FindHandle(asset);
        }

        /// 该身份是否仍存活（可解析）。
        bool IsHandleAlive(const EnvironmentHandle handle) const
        {
            return handle.IsValid() && slot_map.IsAlive(handle);
        }

        /// 句柄版按 URI 取（内部与 `GetOrLoadURI` 同一路径，只是交付身份）。
        EnvironmentHandle GetOrLoadURIHandle(const OSString &uri)
        {
            return HandleOf(GetOrLoadURI(uri));
        }

        /// 句柄版按名字取
        EnvironmentHandle FindHandleByName(const char *name) const
        {
            return slot_map.FindHandle(FindByName(name));
        }

        /// 句柄版按来源路径取
        EnvironmentHandle FindHandleByPath(const OSString &path) const
        {
            return slot_map.FindHandle(FindAssetByPath(path));
        }

        /// 句柄版按下标取（越界返回无效身份）
        EnvironmentHandle HandleAt(const int index) const
        {
            return slot_map.FindHandle(GetAssetAt(index));
        }

        /// 把当前全部身份拷进调用方缓冲，返回身份数（生产代码唯一允许的整表遍历入口）
        int SnapshotHandles(ValueArray<EnvironmentHandle> &out) const
        {
            out.Clear();

            for (int i = 0; i < assets.GetCount(); ++i)
            {
                const EnvironmentHandle handle = HandleOf(assets.GetElementPointerAtPosition(i));

                if (handle.IsValid())
                    out.Add(handle);
            }

            return out.GetCount();
        }

        EnvironmentSlotMap::Stats GetHandleStats() const { return slot_map.GetStats(); }

        /// 本表注册域身份（0 = 尚未建域）；外壳的活信标按它对账。
        uint64 GetHandleDomain() const { return slot_map.GetDomain(); }

        /// 注入份额注册表（非拥有）。重复调用幂等。
        ///
        /// **刻意不安装最后归还钩子**：安装一个「归零即退休」的钩子会把
        /// 「消费者不再需要」错当成「管理侧决定销毁」。退休只能由
        /// `RequestRelease()` 显式发起；归零留下的占位由 `ReconcileLastReturns()`
        /// 在无退休意图时撤销（与 `BufferManager` 同一口径）。
        void SetHolders(ResourceHolderRegistry<EnvironmentTag> *holders) noexcept
        {
            holders_ = holders;
        }

        /// 该身份是否仍有在世份额（未注入注册表 ⇒ false）。
        bool HasShares(const EnvironmentHandle handle) const noexcept
        {
            return holders_ && handle.IsValid() && holders_->HasAny(handle);
        }

        /// 发行一份份额；未注入注册表 / 身份不可解析 / 已进入退休 ⇒ 失败（fail-closed）。
        bool AcquireShare(const EnvironmentHandle handle,
                          ResourceHolderShare<EnvironmentTag> &out_share)
        {
            if (!holders_ || !handle.IsValid() || IsClosing(handle))
                return false;

            if (!slot_map.IsAlive(handle))
                return false;

            // 上一次最后归还留下的占位：没有退休意图 ⇒ 撤销后重新发行；
            // 有退休意图（上面已拒）⇒ 绝不撤销，否则等于复活已闭入的身份。
            if (holders_->HasPendingReturn(handle))
            {
                if (IsClosing(handle))
                    return false;

                holders_->WithdrawPendingReturn(handle);
            }

            return holders_->Acquire(handle, out_share) == HolderAcquireStatus::Ok;
        }

        /// 该身份是否已进入退休（准入已关闭、等待执行）。
        bool IsClosing(const EnvironmentHandle handle) const noexcept
        {
            return handle.IsValid() && retire_book_.IsClosing(handle);
        }

        uint32 PendingRetirementCount() const noexcept { return retire_book_.PendingCount(); }

        /**
         * 受理一次单资产退休请求。
         *
         * 与 `Clear()` 的分工：`Clear()` 是整表关闭；本入口是单条退休，受理后
         * 立刻关闭该身份的准入（新份额被拒），执行由 `PumpRetirement()` 推进 ——
         * 不在这里同步销毁，避免在份额归还调用栈里重入。
         */
        RetireAcceptStatus RequestRelease(const EnvironmentHandle handle)
        {
            if (!handle.IsValid() || !slot_map.IsAlive(handle))
                return RetireAcceptStatus::RejectedInvalid;

            if (!retire_book_bound_)
                return RetireAcceptStatus::RejectedUnavailable;

            return retire_book_.Request(handle);
        }

        /// 泵动退休簿；返回本次真正退休的条数。
        uint32 PumpRetirement()
        {
            // R3-b：先排空跨线程归还，再清已失效身份的占位。
            if (holders_)
            {
                holders_->DrainOrphans();
                holders_->ReapStalePendingReturns();
            }

            // 没有退休意图的归零占位不承担任何责任，必须清掉，否则台账容量被历史
            // 记录占满（见 `ReconcileLastReturns` 的注释）。
            ReconcileLastReturns();

            if (retire_book_.PendingCount() == 0)
                return 0;

            return retire_book_.Pump(this, &OnExecuteRetirement);
        }

        /// 在世消费者份额数（未注入注册表 ⇒ 0）。
        uint32 LiveShareCount() const noexcept
        {
            return holders_ ? holders_->LiveShareCount() : 0u;
        }

        /**
         * 清空表。
         *
         * 顺序不能换：份额作废要等身份已不可解析之后（`ResourceHolderRegistry::
         * Forget` 在权威仍判存活时返回 `IdentityAlive` 并原样保留份额）。
         *
         * **R2-b**：整体清理与单条退休必须共用同一份额门 —— 仍有在世份额时
         * 原样保留（身份、载荷、份额都不动）并返回 false，绝不"整表抹掉"。
         *
         * 非公开：本表是 `ecs::EnvironmentSystem` 的值成员，整表清理只属于其关闭
         * 仲裁；业务层可调用等于给自己一个「悄悄端掉环境配置」的入口。
         */
    private:
        bool Clear();

        friend class ::hgl::ecs::EnvironmentSystem;
        friend struct EnvironmentAssetRegistryTestAccess;
    };//class EnvironmentAssetRegistry
}//namespace hgl::scene
