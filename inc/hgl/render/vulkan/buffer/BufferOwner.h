#pragma once

#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/render/vulkan/buffer/BufferPolicy.h>
#include<hgl/render/vulkan/buffer/BufferContentSource.h>
#include<hgl/render/vulkan/buffer/GPUBuffer.h>
#include<hgl/render/vulkan/buffer/BufferObjectRegistry.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKFrameSubmission.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/sync/Atomic.h>
#include<hgl/type/Smart.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl{
/**
 * 前向声明即可：令牌里只存它的弱引用（指针语义），完整定义由
 * `<hgl/core/ResourceControlStore.h>`（经 `<hgl/core/ResourceBorrow.h>`）提供。
 */
template<typename Tag, typename Payload> class ResourceControlStore;
}//namespace hgl

namespace hgl::render::vulkan{

class BufferOwner;

/**
 * BufferLiveness —— 载荷存活令牌（无载荷控制块）。
 *
 * 视图/长期缓存**只**持它的 `WeakPtr`，绝不持载荷裸指针。
 * 载荷析构 ⇒ 强引用归零 ⇒ `WeakPtr::lock()` 返回空；
 * 载荷在**同一地址**重建 ⇒ 新对象铸造**新令牌** ⇒ 旧视图的弱引用依旧锁不住。
 * 这样「身份复核」不再需要解引用载荷，UAF 与 ABA 假阳性同时被消除。
 *
 * 令牌还承载**登记身份**（`owner_id`/`generation`）：载荷未进句柄表时两者恒为 0，
 * 登记成功时由 `BufferOwner::BindHandle` 一次性盖入。绑定方（视图/长期缓存）
 * 复核时把「锁得住」与「令牌里的身份/代际与绑定时一致」两件事一起比对，
 * 于是「取了指针但从未登记」的载荷不再被误判成已登记，同址重建也不会假命中。
 *
 * 令牌还携带**登记所在控制存储的弱引用**（`control_store`，由登记事务盖入）：
 * 视图发起真实租约时要先拿到这张表，而拿到表的唯一安全途径就是令牌 ——
 * 从视图持有的裸 `buffer` 取表等于「先解引用可能已死的载荷，再指望它保护自己」，
 * 逻辑上本末倒置。表随注册表一起销毁 ⇒ 弱引用锁不住 ⇒ 视图退化为「只有窗口可用性、
 * 没有租约」，与未登记数据源同一口径，不会崩。
 */
struct BufferLiveness
{
    uint64_t owner_id   = 0;   ///< 登记时的载荷身份（0 = 该载荷从未登记）
    uint32_t generation = 0;   ///< 登记时的槽位代际（0 = 该载荷从未登记）

    /// 登记所在控制存储（弱引用）。未登记 / 表已销毁 ⇒ 锁不住。
    hgl::WeakPtr<hgl::ResourceControlStore<hgl::BufferTag, BufferOwner>> control_store;
};//struct BufferLiveness

/**
 * Buffer 载荷的进程唯一身份序号（从 1 起，0 保留给「无资源」）。
 *
 * 与 `Texture::unique_id_` 同一口径：用途集合（`ResourceUseSet`）按
 * `(owner_id, generation)` 认资源。缓冲被销毁后重建得到的是 **新对象、新序号**；
 * 而**同槽位复用**（旧载荷已销毁、新载荷拿到同一 slot_index）只靠 owner_id 也能
 * 区分，却区分不了「缓存键里只存了槽号/地址」的那些长期绑定 —— 因此登记进句柄表
 * 的载荷额外带上槽位代际（见 `GetBufferVersion()`），代际随每次重分配递增。
 */
inline uint64_t NextBufferOwnerID()
{
    static hgl::atom_uint64 next_uid{1};
    return next_uid.fetch_add(1,std::memory_order_relaxed);
}

/**
 * Aggregate holding the three Vulkan handles owned by any GPU buffer.
 * Formerly defined inside VKBuffer.h; moved here so BufferOwner can use it
 * without creating a circular dependency.
 */
struct DeviceBufferData
{
    VkBuffer                buffer  = nullptr;
    DeviceMemory           *memory  = nullptr;
    VkDescriptorBufferInfo  info;
    BufferUsageFlags        usage   = BufferUsageFlags{};
    VkDeviceSize            size    = 0;
};//struct DeviceBufferData

/**
 * BufferKind — 载荷的 Buffer 子类判别位。
 *
 * 为什么需要：Buffer 句柄表（`GenerationalSlotMap<BufferTag, BufferOwner>`）的载荷
 * 取**基类**，这样 VertexAttribBuffer / 索引缓冲 / Buffer / 间接缓冲可以共用同一张表与同一个域。
 * 但 `ResourceHandle` 的位布局里没有子类字段，句柄本身无法区分「这是索引缓冲还是 VertexAttribBuffer」。
 * 于是把判别位放在载荷上：按索引缓冲解析时必须核对 `GetBufferKind()==Index`，
 * 否则 `static_cast<IndexBuffer *>` 就是把 VertexAttribBuffer 当索引缓冲用的类型混淆。
 *
 * `Unknown` 是**未纳入所有权**的诚实标记：四个内置子类（VertexAttribBuffer / 索引缓冲 / Buffer/
 * 间接缓冲）在构造函数里各自置位，仍留在 `Unknown` 的载荷即「尚未接入句柄表的
 * 自定义子类」，按句柄解析时一律被 kind 门拒绝。
 */
enum class BufferKind : uint8
{
    Unknown      = 0,
    General      = 1,   ///< Buffer（UBO/SSBO/INBO）
    VertexAttrib = 2,   ///< VertexAttribBuffer
    Index        = 3,   ///< IndexBuffer
    Indirect     = 4,   ///< IndirectCommandBuffer
};//enum class BufferKind

/**
 * 内容捕获范围证明（c04-range-coverage）。
 *
 * `CaptureContent` 的字节只有在**能证明覆盖了这条缓冲的逻辑全量**时，才可能代表
 * 「整条缓冲的最新内容」。仅凭调用方给的 `byte_size` 无法区分：
 *   - 整条独占分配（可以无损恢复）；
 *   - 共享池段 / 子分配（偏移非 0 或范围更大）—— 捕获到的是局部，恢复时会把
 *     其余区段静默丢掉，这正是不可接受的「无损假象」；
 *   - 分配器 padding（DeviceMemory 比逻辑范围更大）—— padding 不属于内容。
 *
 * 因此载荷必须显式交出「内容范围 + 是否独占整条分配」，默认值（`exclusive=false`）
 * 表示**没有证明**，捕获一律 fail-closed。
 */
struct BufferContentRange
{
    uint64_t offset    = 0;      ///< 逻辑内容在分配内的起点（通常 0）
    uint64_t byte_size = 0;      ///< 逻辑内容字节数（不含分配器 padding）
    bool     exclusive = false;  ///< 是否为「整条独占分配」的逻辑全量
};//struct BufferContentRange

/**
 * 内容写入权威（c04-write-authority）。
 *
 * 「能不能声明无损/可恢复」不只取决于镜像是否覆盖全量，还取决于**有没有未知写入**：
 *  - `CpuManaged`：所有会改变字节的入口都在受管路径上（`Write`/`Map`/`Flush`/
 *    `MarkDirty`/上传完成回调都会让镜像失效），因此镜像可以代表最新内容；
 *  - `ShaderWritable`：该缓冲可能被**着色器或原始路径**直接写，引擎没有任何
 *    可观测回调。此时镜像随时可能陈旧，任何「无损」声明都必须被自动拒绝——
 *    而不是靠调用方记得手工 `InvalidateContent()`。
 *
 * 默认取最保守的一档：没有显式声明就按「可能被未知写入」处理。
 */
enum class BufferContentWriteAuthority : uint8
{
    ShaderWritable = 0,  ///< 可能被着色器/原始指针写：不得声明无损
    CpuManaged,          ///< 写入全部经受管入口：镜像可代表最新内容
};

inline const char *GetBufferContentWriteAuthorityName(const BufferContentWriteAuthority value) noexcept
{
    switch (value)
    {
        case BufferContentWriteAuthority::CpuManaged:     return "CpuManaged";
        case BufferContentWriteAuthority::ShaderWritable: return "ShaderWritable";
    }
    return "Unknown";
}

/**
 * BufferOwner — thin base class for all GPU buffer types.
 *
 * Owns: VkBuffer + DeviceMemory + GPUBuffer (upload path).
 * Shared by Buffer (UBO/SSBO), VertexAttribBuffer, IndexBuffer, IndirectCommandBuffer<T>.
 *
 * Destructor: if staged_source is set, delegates cleanup to it (it owns the allocations).
 *             Otherwise destroys buf.buffer via vkDestroyBuffer and deletes buf.memory.
 */
class BufferOwner
{
protected:

    VkDevice         device        = VK_NULL_HANDLE;
    DeviceBufferData buf;

    // Owns the GPUBuffer implementation for write routing + lifecycle.
    // Set by factory via SetStagedSource(). nullptr only for pure device-local buffers.
    GPUBuffer      *staged_source = nullptr;

    // ECS routing hint — set by factory via SetUpdateClass.
    BufferUpdateClass update_class = BufferUpdateClass::Default;

    // 子类判别位：由子类构造函数置位，句柄表按它拒绝错类型解析。
    BufferKind buffer_kind = BufferKind::Unknown;

    // 资源身份：用途集合/依赖闭包按它认资源（见 NextBufferOwnerID 注释）。
    uint64_t owner_id_ = NextBufferOwnerID();

    /// 句柄表里代表「真实拥有这份分配」的那个句柄。未登记的载荷保持无效句柄。
    /// 由登记事务在槽位提交成功后写入一次（见 `BindHandle`），之后只读。
    BufferHandle handle_;

    /**
     * 本体（分配对象）身份：构造时由 `BufferObjectRegistry` 登记并绑定。
     *
     * 与 `handle_`（托管访问/借用表）是不同职责。用途账本只认这一份身份，
     * 因此设备工厂直接创建的 staging / 回读缓冲同样有权威身份，不会因为
     * 「没进 BufferManager」而被用途账本拒绝。
     */
    BufferObjectHandle object_handle_;

    /// 存活令牌：本对象存在期间一直持有强引用；外部只能取弱引用做存活复核。
    /// NSDMI 保证**所有**子类（含默认构造路径）都铸造独立令牌。
    hgl::SharedPtr<BufferLiveness> liveness_{new BufferLiveness};

    /// 内容来源（阶段 C11）：创建/重传提交的字节与版本，决定能否无损卸载。
    BufferContentSource content_source;

    BufferOwner() { RegisterBufferObjectIdentity(this); }

    BufferOwner(VkDevice d, const DeviceBufferData &b) : device(d), buf(b) { RegisterBufferObjectIdentity(this); }

private:

    static void OnStagedContentWritten(void *user) noexcept
    {
        if (user)
            static_cast<BufferOwner *>(user)->InvalidateContent();
    }

protected:

    virtual ~BufferOwner();

    /// 引擎内部销毁入口（定义在 detail/BufferLifecycleAccess.h）。
    friend struct BufferLifecycleAccess;

    /// 载荷簿（`PayloadLedger<BufferOwner>`）的唯一销毁点经 `AutoDelete` 完成。
    friend class ::hgl::AutoDelete<BufferOwner>;

public:

            VkBuffer                    GetBuffer    () const { return buf.buffer; }
            VkDevice                    GetVkDevice  () const { return device; }
            DeviceMemory               *GetMemory    () const { return buf.memory; }
            VkDeviceMemory              GetVkMemory  () const { return buf.memory->operator VkDeviceMemory(); }
    const   VkDescriptorBufferInfo     *GetBufferInfo() const { return &buf.info; }
            VkDeviceSize                GetSize      () const { return buf.info.range; }

    /**
     * 绑定上传实现，并注册「真实写入」通知：经 staged source 的 Write/Map/
     * MarkDirty 都会让本载荷的内容镜像失效，避免绕过包装层直接写入后仍宣称
     * 镜像是最新内容。
     */
    void        SetStagedSource(GPUBuffer *s)
    {
        if (staged_source && staged_source != s)
            staged_source->SetContentWrittenHook(nullptr, nullptr);

        staged_source = s;

        if (staged_source)
            staged_source->SetContentWrittenHook(&OnStagedContentWritten, this);
    }

    GPUBuffer *GetStagedSource()         const { return staged_source; }

    GPUBuffer       *GetGPUBuffer()       { return staged_source; }
    const GPUBuffer *GetGPUBuffer() const { return staged_source; }

    void              SetUpdateClass(BufferUpdateClass c) { update_class = c; }
    BufferUpdateClass GetUpdateClass()               const { return update_class; }

    BufferKind        GetBufferKind()                const { return buffer_kind; }

    /**
     * 绑定句柄表身份。**只由登记事务在 `CommitRegistration` 成功后调用**
     * （生产路径见 `hgl::scene::CommitBufferRegistration`，工厂与调用方共用同一函数）。
     *
     * 一次性写入：同值重复调用幂等返回 true（因此工厂内部绑定后调用方再绑一次无害）；
     * 换值重绑直接拒绝并返回 false —— 若允许改绑，旧句柄的所有持有者会在毫无察觉的
     * 情况下被指向另一块分配。无效句柄一律拒绝，避免把「未登记」写进载荷。
     * 绑定成功的同时把登记身份盖进存活令牌，使 `BufferView::IsBindingValid()`
     * 能真正区分「未登记」与「已登记」（见 `BufferLiveness`）。
     */
    bool BindHandle(const BufferHandle &handle)
    {
        if(!handle.IsValid())
            return false;

        if(handle_.IsValid())
            return handle_ == handle;

        handle_ = handle;

        if(liveness_)
        {
            liveness_->owner_id   = owner_id_;
            liveness_->generation = handle.Generation();
        }

        return true;
    }

    /// 本载荷在句柄表里的句柄；未登记 ⇒ 无效句柄（`IsValid()==false`）。
    BufferHandle GetHandle() const { return handle_; }
    bool         HasHandle() const { return handle_.IsValid(); }

    /**
     * 绑定本体身份。**一次性**：同值幂等返回 true，换值直接拒绝
     * （换绑会让旧身份的所有持有者静默指向另一份分配）。无效句柄一律拒绝。
     */
    bool BindObjectHandle(const BufferObjectHandle &handle)
    {
        if (!handle.IsValid())
            return false;

        if (object_handle_.IsValid())
            return object_handle_ == handle;

        object_handle_ = handle;
        return true;
    }

    /// 本体身份句柄；登记失败时无效（调用方 fail-closed，不得退回计数器）。
    BufferObjectHandle GetObjectHandle() const { return object_handle_; }

    /**
     * 本体身份是否已建立。
     *
     * 未登记 ⇒ 这张分配没有权威身份，用途账本必然拒绝它（上传/compute/间接绘制
     * 会整条静默失效）。因此**工厂不得把这种对象交给调用方**：Device 的
     * 交付门（`AdmitBufferPayload`）据此拒绝出厂。
     */
    bool HasObjectIdentity() const noexcept { return object_handle_.IsValid(); }

    /**
     * 盖入登记所在控制存储的弱引用。**只由登记事务调用**
     * （生产路径见 `hgl::scene::CommitBufferRegistration`，与 `BindHandle` 同处提交点）。
     *
     * 一次性写入：已有值时保持不变并返回 false —— 换表意味着句柄身份与解析后端脱节，
     * 视图会拿着 A 表的租约去 B 表归还。未登记（无令牌）时也返回 false。
     * 之所以存在这个字段：视图发起真实租约必须先取得控制存储，而安全途径只有存活令牌
     * （从视图的裸 `buffer` 取表 = 先解引用可能已死的载荷）。
     */
    bool BindControlStore(const hgl::SharedPtr<hgl::ResourceControlStore<hgl::BufferTag, BufferOwner>> &store)
    {
        if(!store || !liveness_ || liveness_->control_store)
            return false;

        liveness_->control_store = store;
        return true;
    }

    /**
     * 登记所在的控制存储；未登记或表已销毁 ⇒ 空。**全程不解引用载荷之外的任何东西**
     * （`this` 已在本函数内被解引用，故调用方必须先过视图级存活门）。
     */
    hgl::SharedPtr<hgl::ResourceControlStore<hgl::BufferTag, BufferOwner>> GetControlStore() const
    {
        return liveness_ ? liveness_->control_store.lock()
                         : hgl::SharedPtr<hgl::ResourceControlStore<hgl::BufferTag, BufferOwner>>();
    }

    /**
     * 缓冲代际：登记过的载荷 = 槽位代际（≥1，每次重分配递增）；
     * 未登记的载荷 = 0，与「无身份」同义，不会被误当成有效版本。
     *
     * 长期绑定缓存（几何绘制参数行、SSBO 行池、子视图）必须把它一起存下，
     * 否则「同址重建」会让旧 BDA/旧窗口静默命中新缓冲。
     */
    uint32_t     GetBufferVersion() const { return handle_.Generation(); }

    /**
     * 载荷存活令牌的弱引用。绑定方（视图/长期缓存）只保存它，
     * 复核时 `lock()` 非空即「本对象仍然存活」，全程不接触载荷内存。
     */
    hgl::WeakPtr<BufferLiveness> GetLiveness() const { return liveness_; }

    /// 进程唯一身份（0 不会出现）；用途集合/依赖闭包的资源键来源。
    uint64_t          GetUniqueID()                  const noexcept { return owner_id_; }

    // ---- 内容来源（阶段 C11 试点前提）------------------------------------

    BufferContentSource       &GetContentSource()       noexcept { return content_source; }
    const BufferContentSource &GetContentSource() const noexcept { return content_source; }

    /**
     * 内容范围证明。默认「没有证明」⇒ 捕获被拒（fail-closed）。
     * 能证明自己独占整条分配的载荷必须覆盖此入口。
     */
    virtual BufferContentRange GetContentRange() const noexcept { return BufferContentRange{}; }

    /**
     * 内容写入权威。默认「可能被未知写入」⇒ 捕获被拒（fail-closed）。
     * 写入全部经受管入口的载荷必须覆盖此入口。
     */
    virtual BufferContentWriteAuthority GetContentWriteAuthority() const noexcept
    {
        return BufferContentWriteAuthority::ShaderWritable;
    }

    /**
     * 记录创建/重传时提交的最新字节与版本 —— **唯一捕获入口**。
     *
     * 失败条件（任一即拒，且不改变现有内容来源）：
     *   - 载荷没有给出「整条独占分配」的范围证明；
     *   - 提交字节数不等于逻辑内容字节数（局部捕获不得冒充全量）；
     *   - 载荷可能被未知写入（着色器/原始指针）⇒ 镜像无法代表最新内容。
     */
    bool CaptureContent(const void *data, const uint64 byte_size, const uint64 content_version) noexcept
    {
        if (GetContentWriteAuthority() != BufferContentWriteAuthority::CpuManaged)
            return false;

        const BufferContentRange range = GetContentRange();

        if (!range.exclusive || range.byte_size == 0 || byte_size != range.byte_size)
            return false;

        return content_source.Capture(data, byte_size, content_version);
    }

    /// 内容已变但镜像不可用（如 GPU 侧写入）：无损卸载必须被拒绝。
    void InvalidateContent() noexcept { content_source.Invalidate(); }

    /**
     * 用途账本的资源身份：**只**来自句柄表登记的那份分配（`handle_`）。
     *
     * 未登记（`handle_` 无效）⇒ 返回空身份，账本 fail-closed 拒绝。此前用
     * `owner_id_`（独立进程计数器）+ `handle_.Generation()` 拼键，结果是
     * 「同一资源两套身份、不同资源可能同键」。`owner_id_` 现在仅用于存活令牌的
     * 视图绑定诊断，不再参与资源身份。
     */
    ResourceIdentity  GetResourceIdentity() const
    {
        return MakeResourceIdentity(object_handle_);
    }

};//class BufferOwner

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
