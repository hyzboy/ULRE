#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/type/ValueArray.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/render/vulkan/VKSubmissionToken.h>

#include<hgl/render/vulkan/VkFwd.h>

/**
 * GeometryRetirement —— Geometry 的**退休记录**与分步归还（批次 R4 ③④）。
 *
 * 为什么需要一张独立的表：一个 Geometry 的资源散落在 11 个池段 + 1 个 ID 上，归还这些
 * 资源的前提是「GPU 不再引用它们」，而这需要按依赖集分步证明（R4-e 的 `QueryRetireGate`）。
 * 只要证明过程可能**部分成功**，就不能把进度记在 `Geometry` 对象上 —— 对象可能先被销毁，
 * 也可能被上层误当成还活着继续用。于是把「还剩什么没归还」搬进这条纯 CPU 的记录：
 *
 * | 记录里存 | 为什么 |
 * |----------|--------|
 * | `payload`（ID + 全部 range） | 归还清单；与对象是否存活无关（`DetachRetirePayload` 已把对象交空） |
 * | `released_bits` | 每一步成功才置位 ⇒ 重试天然幂等，绝不重复归还同一段 |
 * | `pool` + `owner_generation` | 归还时必须确认还是**同一个**注册表（R4-d：代变了就停步报错，不能按旧行号归还） |
 * | `geometry` + `asset` | 末段销毁这两个对象（受理后记录是它们的唯一所有者） |
 *
 * 归还顺序（与 `~Geometry()` 的既有口径一致，只是可以停在任意一步）：
 *
 * ⓪ 证据闸门 → ① 基行清零 → ② Cluster 六段 → ③ Meshlet 四段 → ④ MeshDrawParams ID → ⑤ 销毁 Geometry → ⑥ 销毁句柄
 *
 * ⓪ 是 R4-c 加的：①~④ 都是**按行号写池**的动作，行号只有在「同一个注册表实例、且已证明
 * GPU 不再引用」的前提下才还有意义。证据不足时必须整条记录原样停下 —— 一个字节都不归还。
 * 否则注册表换代后（设备重建 / pool `Release()`），旧记录会拿旧行号去清零新实例的行，
 * 那是比泄漏严重得多的破坏。
 *
 * ①失败时**不归还任何 range / ID**：基行还指向这些段，行号被复用后生成内核会读到脏基址。
 * ②③的顺序可以互换（同属「段」层），但都必须在④之前 —— ID 一还，行号随时可能被新几何体占用。
 *
 * 记录本身是 POD（无字符串、无智能指针、无非平凡析构），因此可以放进 `hgl::ValueArray`。
 * 拒绝原因等字符串只在受理点用于日志，不进入记录。
 */
namespace hgl::scene
{

class GeometryAsset;
class GlobalSSBOBufferRegistry;

/// 退休记录的进度位（`GeometryRetireRecord::released_bits`）。只有置位才代表「这一步已完成」。
enum GeometryRetireBit : uint32_t
{
    RB_NONE                   = 0u,

    /// ① `ClusterGeometryBasePool[geometry_id]` 已写全零行。置位后才允许归还任何段 / ID。
    RB_BASE_ROW_CLEARED       = 1u << 0,

    /// ② Cluster 六段（meta / descriptor / bounds / group / member / leaf）
    RB_CLUSTER_META           = 1u << 1,
    RB_CLUSTER_DESCRIPTOR     = 1u << 2,
    RB_CLUSTER_BOUNDS         = 1u << 3,
    RB_CLUSTER_GROUP          = 1u << 4,
    RB_CLUSTER_MEMBER         = 1u << 5,
    RB_CLUSTER_LEAF           = 1u << 6,
    RB_CLUSTER_DGF            = 1u << 14,
    RB_CLUSTER_ALL            = RB_CLUSTER_META | RB_CLUSTER_DESCRIPTOR | RB_CLUSTER_BOUNDS |
                                RB_CLUSTER_GROUP | RB_CLUSTER_MEMBER | RB_CLUSTER_LEAF |
                                RB_CLUSTER_DGF,

    /// ③ Meshlet 四段（descriptor / bounds / vertex / triangle）
    RB_MESHLET_DESCRIPTOR     = 1u << 7,
    RB_MESHLET_BOUNDS         = 1u << 8,
    RB_MESHLET_VERTEX         = 1u << 9,
    RB_MESHLET_TRIANGLE       = 1u << 10,
    RB_MESHLET_ALL            = RB_MESHLET_DESCRIPTOR | RB_MESHLET_BOUNDS |
                                RB_MESHLET_VERTEX | RB_MESHLET_TRIANGLE,

    /// ④ `MeshDrawParams` 行号已归还
    RB_GEOMETRY_ID            = 1u << 11,

    /// ⑤ `Geometry` 对象已销毁（`geometry` 同时置空）
    RB_GEOMETRY_DELETED       = 1u << 12,

    /// ⑥ 句柄已销毁（`asset` 置空。句柄已从注册器 `assets` 表移出，记录是它的唯一所有者）
    RB_ASSET_DETACHED         = 1u << 13,

    /// 池资源全部归还完毕（①②③④）。⑤⑥ 只涉及 CPU 对象，不影响池占用。
    RB_POOL_RELEASED_ALL      = RB_BASE_ROW_CLEARED | RB_CLUSTER_ALL | RB_MESHLET_ALL | RB_GEOMETRY_ID,

    /// 记录彻底走完
    RB_ALL                    = RB_POOL_RELEASED_ALL | RB_GEOMETRY_DELETED | RB_ASSET_DETACHED,
};//GeometryRetireBit

/**
 * 退休记录的粗粒度阶段（由 `released_bits` **推导**，不单独存储，避免两份进度互相漂移）。
 * R4-c 的分步泵按阶段决定「这一步需要哪份 GPU 证据」。
 */
enum class GeometryRetireStage : uint8_t
{
    Pending     = 0,    ///<还没归还任何东西（含受理失败）
    BaseCleared = 1,    ///<①完成，段/ID 待归还
    RangesDone  = 2,    ///<②③完成，ID 待归还
    PoolDone    = 3,    ///<①②③④完成，池占用已清零；只剩对象与句柄
    Complete    = 4,    ///<⑤⑥完成，记录可出表
};//GeometryRetireStage

/**
 * ⓪ 证据闸门的结论（R4-c，R5-c 扩展）。
 *
 * 口径与 `GlobalSSBOBufferRegistry::CollectRetiredRowPools(completed_epoch)` 一致：
 * **没有证明静默就什么都不回收**。区别在于这里要证明的是「行号还能不能被安全写」，
 * 所以除闸门位外还要核对注册表的实例代。
 *
 * 两条证据的地位**不等价**（S1 修订）：
 * - 关闭期成对静默（准入已关 + 退休已开）⇒ 唯一可信的证据，可以回收 `UINT64_MAX` 的 pin；
 * - 运行期水位线（R5-c 引入）⇒ **尚未成立**。`ready_epoch = 归零时的提交数 + 宽限`
 *   只能说明「第 N+3 次提交已证明完成」，它覆盖不了三类事实：
 *     1. 归零时已录制但尚未提交的命令（不计入 `GetSubmitCount()`，宽限再大也不覆盖）；
 *     2. 其它队列/其它 frame-slot 的 `Queue` 序号域（各 wrapper 独立计数，跨域比较无意义）；
 *     3. 阈值与水印来自不同实例（RT 重建、帧槽轮转、多世界）。
 *   因此运行期有界证据默认关闭：只有注册表**显式解除门禁且绑定时钟**时泵才会采信
 *   （见 `GeometryAssetRegistry::IsBoundedRetireEvidenceActive`）。在生产接线换成
 *   「不可变提交 token + 完成证明租约」（S3）之前，任何单资产入口都保持 pin。
 */
enum class GeometryRetireGate : uint8_t
{
    Ready            = 0,    ///<证据齐备（或本就无池资源要归还），允许推进 ①~④
    PoolMissing      = 1,    ///<持有行号却没有注册表 ⇒ 无从归还，永久挂住（leak_and_report）
    PoolRetireClosed = 2,    ///<静默凭据不足（准入仍开 或 退休位未开）⇒ 下一轮再看
    PoolStale        = 3,    ///<注册表已换代 ⇒ 行号属于上一个实例，绝不能再写，永久挂住
    BorrowHeld       = 4,    ///<身份仍被借用持有 ⇒ 载荷未交还，整条记录停步（可恢复，见 identity_deferred）
};//GeometryRetireGate

/**
 * @brief 有界退休的宽限（R5-c）：以「已成功提交」次数计。
 *
 * 设计意图：引用归零发生在第 N 次提交之后，再等 3 次提交，`proven_completed >= N + 3`
 * 大概覆盖「提交 → 完成」的抖动（与 `MaterialTextureConfigurationRetireEpochDelay = 3u`
 * 同一量级）。
 *
 * ⚠ S1 结论：**这不是完成证明**，固定宽限也无法变成完成证明 —— 已录制未提交的命令不进
 * 计数，跨队列/跨帧槽时连比较的基准都没有。本常量连同 `GeometryRetireEpochFromSubmit`
 * 只在门禁被显式解除时才参与裁决（默认不解除），并在 S3 用真实提交凭据替换。
 * 不得因为「等得起更多帧」就调大它来换取运行期可卸载。
 */
constexpr uint64_t kGeometryRetireEpochDelay = 3ull;

/**
 * @brief 由「引用归零那一刻的提交计数」推出有界阈值 —— 全套逻辑的**唯一算法**。
 *
 * 为什么单独立成纯函数：这条算法决定「一次卸载最早什么时候可能影响 GPU」，
 * 是整个 R5-c/d 的安全性定义所在。把它藏进 `BeginRetire` 就只能靠读源码相信它；
 * 提出来以后可以逐个边界断言（0 不造凭据、+delay、溢出方向）。
 *
 * `submit_serial == 0` ⇒ `UINT64_MAX`：队列还没注册环、或从未成功提交过，此时
 * 「0 + 3」会被误当成一个真实且很容易追平的水位线（假证明 = UAF 方向），必须退回 pin。
 *
 * 注意本函数**只在时钟可信的前提下**才有意义：`submit_serial` 必须来自与水印同一个
 * `Queue` 实例（同一序号域）。跨域调用属于 S3 要消除的缺陷，不由本函数负责。
 */
inline uint64_t GeometryRetireEpochFromSubmit(const uint64_t submit_serial)
{
    return (submit_serial > 0ull) ? (submit_serial + kGeometryRetireEpochDelay) : UINT64_MAX;
}

/// 退休记录（POD）。见文件头注释。
struct GeometryRetireRecord
{
    GeometryAsset *            asset           = nullptr;   ///<被退休的句柄(拥有;受理后注册器已放弃所有权)
    Geometry *                 geometry        = nullptr;   ///<已移交载荷的几何体(拥有,末段 delete)
    GlobalSSBOBufferRegistry * pool            = nullptr;   ///<资源所属注册表(不拥有)
    uint64_t                   owner_generation= 0;         ///<移交时记录的注册表代(防跨代归还)
    GeometryRetirePayload      payload;                     ///<归还清单
    uint32_t                   released_bits   = RB_NONE;   ///<进度位

    /// 最近一次泵 ⓪ 的结论（`GeometryRetireGate`）。只用于诊断与记账，不参与进度判定。
    uint8_t                    last_gate       = 0;

    /// 被泵检查的次数（含证据不足的空转）。用于证明「泵在跑但确实没归还任何东西」。
    uint32_t                   pump_attempts   = 0;

    /**
     * @brief 有界退休阈值（R5-c）：本记录归还的池行最早可回收的「已成功提交」计数。
     *
     * - `UINT64_MAX`（默认）= 无界：只有关闭期成对静默点才能回收（旧行为，pin 模式）。
     * - 有限值 = 由资产引用归零点绑定的提交时钟给出（`submit_serial + delay`）。
     *   泵在 `proven_completed >= ready_epoch` 时即可放行 ⓪，且归还池时把该阈值一并
     *   交给池（`ReleaseRowRange/ReleaseID` 的 `ready_epoch`），使「泵放行」与
     *   「池回收」用同一个阈值，不会出现泵说完成了、池却按另一套标准再挂一轮。
     */
    uint64_t                   ready_epoch     = UINT64_MAX;

    /**
     * @brief 身份已逻辑失效，但载荷仍被借用扣留（`SlotReleaseResult::DeferredUses`）。
     *
     * `GenerationalSlotMap::ReleaseSlot` 在有借用在手时**不交出载荷**：槽表把它留到
     * 最后一次 `ReturnBorrow` 才放进 `pending_released`。此时 `asset`/`geometry` 虽然
     * 已经「不可再被解析」，却仍然是借用者手上的活对象 —— 在这里 delete 就是直接的
     * use-after-free，比 GPU 静默证据不足更紧迫。
     *
     * 因此本位为真 ⇒ ⓪ 一律给出 `BorrowHeld`，整条记录（含末段销毁）停步。
     * 解除方式只有一条：注册器每轮泵先 `TakePendingReleased` 接回真正交还的载荷，
     * 匹配到本记录后清位。它是**可恢复**阻塞，不计入永久挂住。
     */
    bool                       identity_deferred = false;

    /**
     * @brief 受理这条记录时依据的**不可变提交凭据**（S3 / rh7-open-geometry-gate）。
     *
     * 无效（默认）= 本记录不是凭据受理的，行为与 S1/S2 完全一致：⓪ 只认关闭期成对静默，
     * 或显式解除门禁后的运行期水位。有效 = 受理方给出了「哪一次提交之后 GPU 不再引用这些行」
     * 的具体证据，此时 ⓪ 改由 `credential_proven` 裁决，**不再看全局门禁标志**。
     *
     * 为什么把凭据存进记录而不是查全局：全局标志一开就对所有调用者放行，包括那些拿不出
     * 任何凭据的调用者。凭据随记录走 ⇒ 准入是**逐条**的，没有凭据的记录永远保持 pin。
     */
    ::hgl::render::vulkan::GpuSubmissionToken         credential;

    /**
     * @brief 上面那条凭据是否已取得完成证明（由退休泵用判定器刷新）。
     *
     * 完成证明是**单调**的：一旦证明完成就不会回退（见 `DeviceQueueCompletionOracle`
     * 文件头「不取证据租约的理由」），所以这里缓存派生结论是安全的，泵每轮只做「或」不做赋值覆盖。
     * 未取得证明 ⇒ ⓪ 给出 `PoolRetireClosed`（可恢复阻塞），记录留在表里等下一轮。
     */
    bool                       credential_proven = false;

    /// 默认构造 = 一条空记录（`ValueArray::Resize` 等按值填充路径需要）。
    GeometryRetireRecord() = default;

    GeometryRetireRecord(GeometryAsset *in_asset,
                         Geometry *in_geometry,
                         GlobalSSBOBufferRegistry *in_pool,
                         uint64_t in_generation,
                         const GeometryRetirePayload &in_payload);

    bool    HasBit(uint32_t bits)const{return (released_bits & bits) == bits;}
    void    SetBit(uint32_t bits){released_bits |= bits;}

    /// 是否还持有全局池资源（①②③④未走完）
    bool    HoldsPoolResources()const{return !HasBit(RB_POOL_RELEASED_ALL);}

    GeometryRetireStage StageOf()const;

    /// 最近一次泵 ⓪ 的结论。首次推进前为 `Ready`（还没查过，按「未阻塞」处理）。
    GeometryRetireGate LastGate()const{return static_cast<GeometryRetireGate>(last_gate);}

    /// 注册表是否已被释放/重建过（代不一致）。为真 ⇒ 禁止按 payload 归还，只能停步报告。
    bool    PoolGenerationMismatch(const GlobalSSBOBufferRegistry *current)const;
};//GeometryRetireRecord

/* ── 分步归还：每步只做一件事，成功才置位，可任意次重试 ───────────────────────
 * 除 `ProbeGate` 外，下面的函数都不做「GPU 是否还在读」的判断 —— 那是调用方（退休泵）
 * 在推进阶段之前必须先拿到的证据。这里的函数只回答「既然证据已经有了，怎么把归还做对」。
 */

/**
 * ⓪ 证据查询：不写任何东西，只回答「现在能不能按 payload 归还」。
 *
 * 四条判据按「越靠前越永久」排序：注册表缺失/换代是**不可恢复**的（只能挂住并计入残留），
 * 凭据不足是**可恢复**的（下一轮或关闭静默点再看）。
 *
 * 静默凭据是**成对**的：`!AreAdmissionsOpen() && IsGPURetireOpen()`。两位默认都是开的，
 * 所以单看退休位等于没有任何证据（F1 的老路）——只有「准入已关 + 退休已开」才是被证明过的
 * 静默点，即 GraphicsContext 关闭序列内部。口径与 Geometry 析构判据保持一致。
 *
 * @param proven_completed_epoch 图形队列「已证明完成」水位线（`GetProvenCompletedSerial`）。
 *        0 = 调用方没有水印（旧行为）。只有记录带**有限** `ready_epoch` 且水印追平它时，
 *        运行期才放行；`ready_epoch == UINT64_MAX`（pin）的记录永远走不到这条出口。
 */
GeometryRetireGate GeometryRetireProbeGate(const GeometryRetireRecord &record,
                                          uint64_t proven_completed_epoch = 0);

/**
 * @brief 运行期凭据判定（R5-c）：纯函数，无注册表依赖 ⇒ 单测可直接钉边界。
 *
 * 两个条件缺一不可：
 * - `ready_epoch` 必须**有限**：`UINT64_MAX` 是 pin 的阈值，只在关闭静默点成立；
 *   任何有限 `proven_completed_epoch` 都不能让 pin 行通过（否则 F1 原样复现）。
 * - 水印必须**追平**阈值：`>=` 而不是 `>`，因为 `ready_epoch` 本身就是「最早可回收」。
 */
inline bool GeometryRetireEpochProven(const uint64_t ready_epoch,
                                      const uint64_t proven_completed_epoch)
{
    return UINT64_MAX != ready_epoch && proven_completed_epoch >= ready_epoch;
}

/**
 * @brief 凭据裁决（S3 / rh7-open-geometry-gate）：纯函数，无注册表/设备依赖。
 *
 * 只在记录**带有效凭据**时被调用（调用方先判 `credential.IsValid()`）。此时唯一的问题是
 * 「这次提交被证明完成了吗」：
 * - 凭据有效且已证明 ⇒ `Ready`，允许推进 ①~④；
 * - 其余一律 ⇒ `PoolRetireClosed`，**可恢复**阻塞，下一轮再看。绝不猜完成。
 *
 * 函数内部再查一次 `IsValid()` 是刻意的 fail-closed：即使调用方漏判，无效凭据也拿不到放行。
 *
 * 刻意不看 `proven_completed_epoch`：那是纯序号量，跨队列/跨帧槽/跨实例都可能不同域，
 * 而凭据自带 `queue_instance` + `device_generation`，判定器已按真实身份路由过。
 * 两条通道混用正是 S1 列出的三类反例，这里保持互斥。
 */
inline GeometryRetireGate GeometryRetireCredentialGate(const ::hgl::render::vulkan::GpuSubmissionToken &credential,
                                                      const bool credential_proven)
{
    return (credential.IsValid() && credential_proven) ? GeometryRetireGate::Ready
                                                       : GeometryRetireGate::PoolRetireClosed;
}

/// 闸门结论的短名（日志/断言用，不进入记录）
const char * GeometryRetireGateName(GeometryRetireGate gate);

/// ① 基行清零。payload 无 ID 时视为已完成。失败 ⇒ 不置位（后续步骤必须停步）。
bool GeometryRetireClearBaseRow(GeometryRetireRecord &record);

/// ②③ 归还 Cluster 六段与 Meshlet 四段。每段独立置位；某段失败只影响该段。
/// 前置条件：基行已清零（未满足 ⇒ 整步拒绝，返回 false）。
bool GeometryRetireReleaseRanges(GeometryRetireRecord &record);

/// ④ 归还 MeshDrawParams 行号。前置条件：基行清零 + 全部 range 已归还。
bool GeometryRetireReleaseID(GeometryRetireRecord &record);

/// ⑤⑥ 销毁 Geometry 与句柄。前置条件：池资源已全部归还（否则对象析构会把未归还的段再还一次），
/// 且身份不再被借用扣留（`identity_deferred` 为假 —— 借用者手上还指着这两个对象）。
bool GeometryRetireFinish(GeometryRetireRecord &record);

/**
 * @brief 证据闸门放行时，把一条记录尽量往后推（⓪→①→②③→④→⑤⑥）。
 *
 * ⓪不通过 ⇒ 整条记录原样留下（不置任何位、不写池、不删对象），只做记账：
 * 递增 `pump_attempts` 并把结论写进 `last_gate`。
 * ⓪通过后按 ①→④ 严格推进，遇到第一步失败即停（不跳步，避免部分归还不可描述）。
 *
 * @param out_gate 非空时回填本轮 ⓪ 的结论，便于调用方按原因分桶记账
 * @param proven_completed_epoch 图形队列已证明完成水位线（口径见 `GeometryRetireProbeGate`）
 * @return 本轮是否有任何推进（`released_bits` 变了，或记录已走完）
 */
bool GeometryRetireAdvance(GeometryRetireRecord &record,
                           GeometryRetireGate *out_gate=nullptr,
                           uint64_t proven_completed_epoch=0);

/// 记录是否已经可以出表（⑤⑥完成）
inline bool GeometryRetireIsComplete(const GeometryRetireRecord &record)
{
    return record.HasBit(RB_ALL);
}

/// 记录是否因 ⓪ 而永久挂住（注册表缺失/换代）。挂住的记录不会再被泵推进，只能计入残留。
/// `BorrowHeld` 不在其列：借用归还后载荷会被交还，记录随即可以继续推进。
inline bool GeometryRetireIsPermanentlyPinned(const GeometryRetireRecord &record)
{
    const GeometryRetireGate gate = record.LastGate();

    return GeometryRetireGate::PoolMissing == gate || GeometryRetireGate::PoolStale == gate;
}

}//namespace hgl::scene
