#pragma once

#include<hgl/log/LogModules.h>
#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

/**
 * 材质数据块注册表 —— 「`mtldata:` 的 URI 进，句柄出」的门面。
 *
 * 与 `MaterialRecipeRegistry` 同构：表拥有句柄（`ManagedArray`，对外一律裸观察
 * 指针），加载入口按扩展名分派，查询覆盖 名字 / 路径 / URI 三种定位方式。
 *
 * ── 三种文件形态都是一个东西 ────────────────────────────────────────────────
 *
 * | 扩展名 | 读法 | 是否带授权形态 | 典型产出者 |
 * |--------|------|----------------|------------|
 * | `.material_data.toml` | `ParseMaterialDataBlockFile` | 有 | 手写 / 示例数据 |
 * | `.material_data.mdb`  | `ReadMaterialDataBlockBinary`（`MDB1`） | 无 | 烘焙器、离线工具 |
 * | `.material_data.fb`   | `DecodeMaterialDataBlockFlat` | 有 | 程序生成（可回读改行） |
 *
 * 三者读完都变成同一份句柄 + 同一份物理行，**上传路径完全共用**；差别只在
 * 「检查器能不能看到字段语义」。`MDB1` 之所以存在，是因为它比 FlatBuffers 更贴近
 * 显存布局 —— 16 字节定长头之后就是纯行区，理论上可以 memcpy 直通。
 *
 * ── 没有图形设备也能用 ──────────────────────────────────────────────────────
 *
 * `LoadFile` / `LoadDirectory` 只做解析与建句柄，不碰 GPU。`UploadAll` 才需要
 * `GlobalSSBOBufferRegistry`，而它传 nullptr 时是**软失败**（句柄停在 `Parsed`）。
 * 于是同一套注册表既能给离线工具做数据校验，也能在设备起来后一键上船。
 *
 * 线程约定：主线程；与所有注册表一致，不做并发保护。
 */

#include <hgl/asset/AssetURI.h>
#include <hgl/core/AssetDomainFacade.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockAsset.h>
#include <hgl/scene/vulkan/assets/MaterialDataRowBinding.h>
#include <hgl/core/AssetAdmissionGate.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceRetireBook.h>
#include <hgl/type/ManagedArray.h>

namespace hgl::scene
{
    class GraphicsContext;
}

namespace hgl::mtl
{
    class MaterialDataBlockRegistry : public ::hgl::AssetAdmissionGate
    {
        ManagedArray<MaterialDataBlockAsset> blocks;

        /**
         * 代际身份槽表（c42-material-data）。
         *
         * 接入前本表只有 `ManagedArray` + 裸观察指针 ⇒ 同一地址重建的块与旧观察者
         * 无法区分（ABA），也没有份额与身份级准入。句柄化后跨帧消费者持
         * `MaterialDataHandle`，失效后解析为 nullptr（fail-closed）。
         */
        GenerationalSlotMap<MaterialDataTag, MaterialDataBlockAsset> slot_map;

        /// 退休簿依赖图。数据块**没有跨资源依赖边**（它们只持有自己那段行区间），
        /// 因此这张图恒为空边集，作用仅是给退休簿提供准入权威。
        ResourceDependencyGraph identity_graph_;

        /// 身份级退休准入。声明在图之后 ⇒ 逆序析构时图比簿活得久（簿按引用绑定图）。
        ResourceRetireBook<MaterialDataTag> retire_book_;

        /// 份额注册表（非拥有）。为空 ⇒ 份额机制未接线，行为与接入前一致。
        ResourceHolderRegistry<MaterialDataTag> *holders_ = nullptr;

        /// 退休簿是否绑定成功；失败则单资产退休受理一律 fail-closed。
        bool retire_book_bound_ = false;

        /// 退休被拒时从表里摘下的句柄数（对象按 O1=leak_and_report 泄漏并计入关闭报告）
        int retained_block_count = 0;

        /// 最近一次「已成功提交」序号（R3-G 口径，由帧边界凭据派发写入）。
        /// 0 表示至今没有成功提交 ⇒ 阈值换算给 UINT64_MAX（永久 pin，与未接线时同行为）。
        uint64_t retire_submit_serial = 0;

        /// 把刚解析好的数据挂进表（唯一建句柄的地方，避免 `new` 散落各处）
        MaterialDataBlockAsset *Attach(MaterialDataBlockFileData &&data,
                                       MaterialDataBlockSpec    &&spec,
                                       scene::MaterialDataBlock &&block,
                                       bool                      has_spec,
                                       const os_char            *label);

    public:

        MaterialDataBlockRegistry()
        {
            // 独立注册域：同类型的两张表（或表销毁后重建）必须得到不同身份，
            // 否则跨表旧句柄会静默命中新表的对象。
            slot_map.BindDomain(
                GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::MaterialData)));

            // fix-asset-object-shells：登记活信标（析构第一件事注销）。
            AssetDomainFacade::Get().Register(slot_map.GetDomain(), this);

            // 身份级退休需要准入权威。图恒无跨资源边，绑定失败必须如实记录：
            // 没有权威就不允许受理单资产退休（fail-closed）。
            retire_book_bound_ = retire_book_.Bind(identity_graph_);

            if (!retire_book_bound_)
                MLogErrorF(ECSCore,"[MaterialDataBlockRegistry] 退休簿依赖图寿命信标绑定失败：单资产退休受理将 fail-closed（Clear()/关闭路径不受影响）");
        }

        ~MaterialDataBlockRegistry()
        {
            // 先注销活信标：外壳从这一刻起确定解析失败，绝不接触正在析构的本表。
            AssetDomainFacade::Get().Unregister(slot_map.GetDomain(), this);

            // 遥测：注销发布者，必须在槽表销毁前完成（账本登记的是槽表地址）。
            GetResourceTelemetryLedger().Unpublish(this);

            // 身份必须确定解析失败，否则消费者会读到已释放槽位（同 `TextureAssetTable`）。
            slot_map.CloseDomain();
        }

        /**
         * TOML 文本 → 句柄。
         *
         * 解析失败也**会**建出句柄并留在表里（`Failed` 态 + `GetParseError()`），
         * 这与「坏配方从表里摘掉」不同：数据块的诊断信息（行号 / 键 / 值）本身
         * 就是工具要显示的内容，摘掉就没东西可显示了。
         */
        MaterialDataBlockAsset *RegisterFromToml(const os_char *label,
                                                 const char *content,
                                                 int content_size);

        /// `MDB1` 字节 → 句柄（坏 magic / 版本 / 行宽 ⇒ `Failed`）
        MaterialDataBlockAsset *RegisterFromBinary(const os_char *label,
                                                   const uint8 *data,
                                                   uint64 size);

        /// FlatBuffers 缓冲 → 句柄（先校验后解码；`Failed` 时 `GetFailureReason()` 有原因）
        MaterialDataBlockAsset *RegisterFromFlat(const os_char *label,
                                                 const uint8 *data,
                                                 uint64 size);

        /// 按扩展名分派读一个文件
        bool LoadFile(const OSString &path);

        /**
         * 异步链路的落地点：提交一份**已解析**的数据块。
         *
         * `failure_reason` 非空表示解析已失败 —— 与同步路径一样建出 `Failed` 句柄
         * 留在表里（诊断信息是工具要显示的内容），`data.parse_error` 里带上行号与键值。
         */
        MaterialDataBlockAsset *CommitParsed(MaterialDataBlockFileData &&data,
                                             MaterialDataBlockSpec    &&spec,
                                             scene::MaterialDataBlock &&block,
                                             bool                      has_spec,
                                             const os_char            *label,
                                             const char               *failure_reason = nullptr);

        /// 扫目录（递归），只收三种合法扩展名
        bool LoadDirectory(const OSString &directory,
                           int *out_file_count = nullptr,
                           int *out_error_count = nullptr);

        /**
         * 把所有尚未上船的句柄整块上传。
         *
         * @param registry 全局池；`nullptr` ⇒ 全部跳过并返回 0（不标 `Failed`）
         * @return 本次新上传成功的块数
         */
        int UploadAll(scene::GlobalSSBOBufferRegistry *registry);

        /**
         * URI 门面：`mtldata:@<name>` 查表，`mtldata:file:<path>` / 裸路径按需加载。
         *
         * 类型段写了别的类型（`geo:...`）⇒ 明确报错返回 nullptr，不当路径去读盘。
         * 包裹 ID 请求若与文件内 ID 不一致则失败；无内嵌 ID 的旧文件只能依赖索引。
         */
        MaterialDataBlockAsset *GetOrLoadURI(const OSString &uri);

        /**
         * URI + 行号 ⇒ 全局绑定（`GetOrLoadURI` + 整块上传 + 取该行号）。
         *
         * 这是给**手工建实体**的示例准备的：它们不走 `RenderableBuilder`，但要设
         * Scene 运行行绑定和 `MaterialData::SetDataResource()`，
         * 需要的恰好就是一个 `GlobalSSBOBinding`。
         *
         * @param pool        全局池；块首次在此上传（同一块重复调用只上传一次）
         * @param uri         数据块 URI（写法同 `GetOrLoadURI`）
         * @param row_index   块内行号（从 0 起；越界即失败）
         * @param out         成功时写入；**失败时保持不动**
         * @return 拿到有效绑定为 `true`
         */
        bool GetRowBinding(scene::GlobalSSBOBufferRegistry *pool,
                           const OSString            &uri,
                           uint32                     row_index,
                           scene::GlobalSSBOBinding         &out);

        /**
         * 受管行绑定：URI + 行号 ⇒ 一份持有数据块身份与消费者份额的行绑定。
         *
         * 依次完成 URI 解析、失败态检查、行号校验、份额取得、整块幂等上传与行绑定
         * 组装；任一步失败都返回 `false`，原因写入 `out.GetStatus()` /
         * `out.GetFailureReason()`（`out` 同时被复位为无效状态）。同一数据块同一行的
         * 重复请求幂等返回成功，不重复上传也不重复取份额。
         *
         * @param pool      全局池；块首次在此上传（同一块重复调用只上传一次）
         * @param uri       数据块 URI（写法同 `GetOrLoadURI`）
         * @param row_index 块内行号（从 0 起；越界即失败）
         * @param out       成功时持有行绑定；失败时携带显式失败报告
         */
        bool GetRowBinding(scene::GlobalSSBOBufferRegistry *pool,
                           const OSString            &uri,
                           uint32                     row_index,
                           MaterialDataRowBinding   &out);

        /// 按块名查（`spec.name`；无名块查不到）
        MaterialDataBlockAsset *FindByName(const char *name);

        /// 按来源路径查（内存注册的块没有路径，恒不命中）
        MaterialDataBlockAsset *FindAssetByPath(const OSString &path);

        /// 按下标取（越界返回 nullptr）
        MaterialDataBlockAsset *GetAssetAt(int index) { return blocks.GetElementPointerAtPosition(index); }

        int GetCount() const { return blocks.GetCount(); }

    private:

        /// 清空表（先按凭据阈值有界退休各自的区间租约，再销毁句柄，
        /// 见 `GlobalSSBORowRangeLease` 与 `MaterialDataBlockAsset::RetireRows`）
        ///
        /// R2-C：退休位关闭时**不销毁**任何句柄 —— 先 `DetachAll()` 把关联断开（否则
        /// 本类作为值成员随宿主析构时，`ManagedArray` 仍会逐个 delete，正是 D2 的形态），
        /// 再把句柄数计入 `GetRetainedCount()`，由关闭报告上报为残留（O1=leak_and_report）。
        bool Clear()
        {
            // R2-b：整体清理不得绕过单条退休的份额门。仍有消费者在世 ⇒ 原样保留。
            const uint32 live_shares = LiveShareCount();

            if(live_shares != 0)
            {
                MLogErrorF(ECSCore,"[MaterialDataBlockRegistry] Clear 被拒绝：仍有 {} 份消费者份额在世（保留数据块，待归还后重试）", live_shares);
                return(false);
            }

            // c42：身份作废要等身份已不可解析之后才受理（权威仍判存活时 `Forget`
            // 返回 IdentityAlive 并原样保留），因此全程先收集句柄，最后统一作废。
            ValueArray<MaterialDataHandle> share_handles;

            if(!RetireAllowed("MaterialDataBlockRegistry::Clear"))
            {
                SnapshotHandles(share_handles);

                retained_block_count += blocks.GetCount();
                blocks.DetachAllElements();

                // 载荷按 O1=leak_and_report 摘出，身份必须同时确定失效。
                slot_map.InvalidateAll();
                ForgetShares(share_handles);
                return(false);
            }

            // 闸门放行后不再直接 blocks.Clear()：那会让句柄析构走租约 Release()，
            // ready_epoch 恒为 UINT64_MAX ⇒ 行永久 pin（行池只增不减）。改为逐块按凭据
            // 阈值有界退休；收不掉的句柄仍按 O1=leak_and_report 摘出并计入残留。
            //
            // 倒序遍历：每轮 i 恒为末元素，DetachByValue/DetachAt 不会把未处理的元素换进来。
            for(int i = blocks.GetCount() - 1; i >= 0; --i)
            {
                MaterialDataBlockAsset *asset = blocks.GetElementPointerAtPosition(i);
                const MaterialDataHandle handle = HandleOf(asset);

                if(handle.IsValid())
                    share_handles.Add(handle);

                // ① GPU 层：行区间先有界退休。收不掉 ⇒ 不销毁载荷（可重试）。
                if(!asset || !asset->RetireRows(retire_submit_serial))
                {
                    if(handle.IsValid())
                        slot_map.Release(handle);

                    blocks.DetachElementAtPosition(i);
                    ++retained_block_count;
                    continue;
                }

                // ② 身份层：先失效，再决定物理销毁（借用中由槽表扣留，归还后收割）。
                MaterialDataBlockAsset *handed_back = nullptr;
                const DataSlotMap::ReleaseResult identity =
                    handle.IsValid() ? slot_map.ReleaseSlot(handle, handed_back)
                                     : DataSlotMap::ReleaseResult::Failed;

                MaterialDataBlockAsset *detached = asset;
                blocks.DetachElementByPointer(detached);     // 摘掉所有权，责任唯一

                if(identity == DataSlotMap::ReleaseResult::Released)
                    delete (handed_back ? handed_back : asset);
                else if(identity == DataSlotMap::ReleaseResult::DeferredUses)
                    { /* 槽表扣留，归还后由 ~slot_map 收尾 */ }
                else if(!handle.IsValid() || slot_map.BorrowCountOf(handle) == 0)
                    delete asset;                   // 从未入表 / 无借用 ⇒ 可直接销毁
            }

            // 兜底：在途预留等不在 blocks 里的槽位同样必须失效。
            slot_map.InvalidateAll();

            ForgetShares(share_handles);
            return(true);
        }

        friend class ::hgl::scene::GraphicsContext;
        friend struct MaterialDataBlockRegistryTestAccess;

    public:

        /// 退休被拒而保留下来的句柄数（关闭报告用）
        int GetRetainedCount() const { return retained_block_count; }

        /// 帧边界写入本帧成功提交的凭据序号（`GpuSubmissionToken::submit_serial`）。
        /// 只接受前进的值：0（无凭据）与回退值都忽略，不得把已有凭据抹掉。
        void NoteSubmitSerial(const uint64_t submit_serial)
        {
            if(submit_serial > retire_submit_serial)
                retire_submit_serial = submit_serial;
        }

        uint64_t GetRetireSubmitSerial() const { return retire_submit_serial; }

        // ── 代际身份 / 借用 / 份额 / 身份级退休（c42-material-data）────────────
        //
        // 与 `TextureAssetTable` / `MaterialRecipeRegistry` 同一形状。既有裸指针
        // 入口（`GetOrLoadURI` / `FindByName` / `FindAssetByPath` / `GetAssetAt`）
        // 保留给**同帧诊断与用例**，生产侧跨帧持有必须改持 `MaterialDataHandle`。

        using MaterialDataBorrow = ResourceBorrow<MaterialDataTag, MaterialDataBlockAsset>;
        using DataSlotMap       = GenerationalSlotMap<MaterialDataTag, MaterialDataBlockAsset>;

        /// 生产借用入口：借用期内即使 `Clear()`/关闭，载荷也推迟到归还后才销毁。
        MaterialDataBorrow Borrow(const MaterialDataHandle handle)
        {
            return MaterialDataBorrow::Borrow(slot_map, handle);
        }

        /// 句柄 → 数据块；失效返回 nullptr。**诊断用途**（计入 unleased_peek）。
        MaterialDataBlockAsset *Resolve(const MaterialDataHandle handle)
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        const MaterialDataBlockAsset *Resolve(const MaterialDataHandle handle) const
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        /// 数据块 → 句柄；不在表中返回无效句柄。
        MaterialDataHandle HandleOf(const MaterialDataBlockAsset *asset) const
        {
            return slot_map.FindHandle(asset);
        }

        /// 该句柄是否仍存活（可解析）。
        bool IsHandleAlive(const MaterialDataHandle handle) const
        {
            return handle.IsValid() && slot_map.IsAlive(handle);
        }

        /// 句柄版按 URI 取（内部与 `GetOrLoadURI` 同一路径，只是交付身份）。
        MaterialDataHandle GetOrLoadURIHandle(const OSString &uri)
        {
            return HandleOf(GetOrLoadURI(uri));
        }

        /// 句柄版按名字取
        MaterialDataHandle FindHandleByName(const char *name)
        {
            return HandleOf(FindByName(name));
        }

        /// 句柄版按来源路径取
        MaterialDataHandle FindHandleByPath(const OSString &path)
        {
            return HandleOf(FindAssetByPath(path));
        }

        /// 句柄版按下标取（越界返回无效句柄）
        MaterialDataHandle HandleAt(const int index) const
        {
            return HandleOf(blocks.GetElementPointerAtPosition(index));
        }

        /**
         * 把当前全部句柄拷进调用方缓冲，返回句柄数。
         *
         * 生产代码唯一允许的「遍历整表」入口：返回句柄而不是裸指针，消费方用
         * `Resolve`/`Borrow` 取临时借用，指针不外存。
         */
        int SnapshotHandles(ValueArray<MaterialDataHandle> &out) const
        {
            out.Clear();

            for (int i = 0; i < blocks.GetCount(); ++i)
            {
                const MaterialDataHandle handle = HandleOf(blocks.GetElementPointerAtPosition(i));

                if (handle.IsValid())
                    out.Add(handle);
            }

            return out.GetCount();
        }

        DataSlotMap::Stats GetHandleStats() const { return slot_map.GetStats(); }

        /// 本表注册域身份（0 = 尚未建域）；外壳的活信标按它对账。
        uint64 GetHandleDomain() const { return slot_map.GetDomain(); }

        /// 注入份额注册表（非拥有）。重复调用幂等。
        ///
        /// **刻意不安装最后归还钩子**：归零只说明「消费者不再需要」，不说明
        /// 「管理侧决定销毁」。退休只能由 `RequestRelease()` 显式发起；归零占位
        /// 由 `ReconcileLastReturns()` 在无退休意图时撤销。
        void SetHolders(ResourceHolderRegistry<MaterialDataTag> *holders) noexcept
        {
            holders_ = holders;
        }

        /// 该句柄是否仍有在世份额（未注入注册表 ⇒ false）。
        bool HasShares(const MaterialDataHandle handle) const noexcept
        {
            return holders_ && handle.IsValid() && holders_->HasAny(handle);
        }

        /// 在世消费者份额总数（未注入注册表 ⇒ 0）。
        uint32 LiveShareCount() const noexcept
        {
            return holders_ ? holders_->LiveShareCount() : 0u;
        }

        /// 发行一份份额；未注入注册表 / 句柄不可解析 / 已进入退休 ⇒ 失败（fail-closed）。
        bool AcquireShare(const MaterialDataHandle handle,
                          ResourceHolderShare<MaterialDataTag> &out_share)
        {
            if (!holders_ || !handle.IsValid() || IsClosing(handle))
                return false;

            if (!slot_map.IsAlive(handle))
                return false;

            // 上一次最后归还留下的占位：没有退休意图 ⇒ 撤销后重新发行；
            // 有退休意图 ⇒ 绝不撤销（撤销会复活已闭入的身份）。
            if (holders_->HasPendingReturn(handle))
            {
                if (IsClosing(handle))
                    return false;

                holders_->WithdrawPendingReturn(handle);
            }

            return holders_->Acquire(handle, out_share) == HolderAcquireStatus::Ok;
        }

        /// 该身份是否已进入退休（准入已关闭、等待执行）。
        bool IsClosing(const MaterialDataHandle handle) const noexcept
        {
            return handle.IsValid() && retire_book_.IsClosing(handle);
        }

        uint32 PendingRetirementCount() const noexcept { return retire_book_.PendingCount(); }

        /**
         * 受理一次单资产退休请求。
         *
         * 与 `Clear()` 的分工：`Clear()` 是整表关闭（不问单条证据）；本入口是单条
         * 退休，受理后立刻关闭该身份的准入（新份额被拒），执行由 `PumpRetirement()`
         * 推进 —— 不在这里同步销毁，避免在份额归还调用栈里重入。
         */
        RetireAcceptStatus RequestRelease(const MaterialDataHandle handle)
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
            // R3-b：先排空跨线程归还，再清已失效身份的占位（否则占位占容量）。
            if (holders_)
            {
                holders_->DrainOrphans();
                holders_->ReapStalePendingReturns();
            }

            ReconcileLastReturns();

            if (retire_book_.PendingCount() == 0)
                return 0;

            return retire_book_.Pump(this, &OnExecuteRetirement);
        }

    private:

        /// 撤销「没有退休意图」的最后归还占位（见 `SetHolders` 的说明）。
        void ReconcileLastReturns();

        /// `@name` 形式的名字查询：`OSString` 与句柄里的 `AnsiString` 用宽窄转换比较，
        /// 不假设两边编码相同。
        MaterialDataBlockAsset *FindByNameOS(const OSString &name);

        /// 退休执行器：无份额时物理退休一次；否则保留等待。
        static RetireExecuteStatus OnExecuteRetirement(void *owner,
                                                      MaterialDataHandle handle,
                                                      void *user);

        /// 从拥有型 `blocks` 摘掉该载荷（不 delete），使物理销毁责任唯一。
        void DetachFromBlocks(MaterialDataBlockAsset *asset);

        /// 让给定身份的份额记录失效。**必须**在身份已不可解析之后调用。
        void ForgetShares(const ValueArray<MaterialDataHandle> &handles) noexcept
        {
            if (!holders_)
                return;

            for (int i = 0; i < handles.GetCount(); ++i)
                holders_->Forget(handles[i]);
        }
    };//class MaterialDataBlockRegistry
}//namespace hgl::mtl
