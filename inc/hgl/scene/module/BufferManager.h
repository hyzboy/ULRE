#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/scene/module/GraphModule.h>
#include<hgl/scene/core/BufferLifecycleBook.h>
#include<hgl/scene/core/CredentialRetireBook.h>
#include<hgl/core/ResourceHolderRights.h>
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/render/vulkan/GeometryBufferAllocator.h>
#include<hgl/render/vulkan/ResourceRetirementRing.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/BufferOwner.h>
#include<hgl/render/vulkan/buffer/BufferAccess.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<source_location>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene{

/// 测试访问器：只用于构造/析构模块（构造函数是私有的）。
struct BufferManagerTestAccess;

/// IBO 退休环：与句柄表同一对 Tag/Payload，直接绑上下文的值成员，无需适配层。
using BufferRetireRing = ::hgl::render::vulkan::ResourceRetirementRing<BufferTag, ::hgl::render::vulkan::BufferOwner>;

/**
 * 释放请求的管理侧结论。
 *
 * `Accepted` 是旧三态无法表达的一态：**请求已被可靠受理**，但身份仍有效
 * （份额/依赖/GPU 证据尚未收敛）。调用方不得重试、也不得把它当成失败；
 * 真正的销毁由泵动推进。
 */
enum class BufferReleaseStatus : uint8
{
    Released = 0,   ///< 身份已失效，载荷所有权已交给退休环（物理销毁可能仍等借用/证据）
    Accepted,       ///< 退休意图已可靠受理，身份仍有效，禁止新份额，等待泵动收敛
    Failed,         ///< 什么都没变：责任仍在调用方（未登记/无权威/重试仍可能成功）
};

GRAPH_MODULE_CLASS(BufferManager), public ::hgl::render::vulkan::GeometryBufferAllocator
{
private:

    /// Buffer 句柄表。**非拥有**：寿命归 `GraphicsContext` 的值成员，本模块只是
    /// 唯一的创建/释放操作方。模块在 `ContributorRetireResources` 阶段即被销毁，
    /// 表若随模块析构就会在准入关闭之前落进违约兜底。为空 ⇒ IBO 创建一律失败。
    ::hgl::render::vulkan::BufferSlotMap *buffer_slots = nullptr;

    /// IBO 退休环。**非拥有**：与句柄表一样归 `GraphicsContext` 的值成员。
    /// 为空 ⇒ 带凭据的退休与静默点释放一律失败（fail-closed，绝不裸 delete）。
    BufferRetireRing *buffer_retire_ring = nullptr;

    /// 凭据退休请求簿。**非拥有**：归 `GraphicsContext` 的值成员。为空 ⇒ 无凭据的
    /// `ReleaseXXX` 拒绝分支保持接线前行为（只拒绝，不留待办）。
    CredentialRetireBook *credential_retire_book = nullptr;

    /// 共享使用权益注册表。**非拥有**：归 `GraphicsContext` 的值成员，寿命长于本模块。
    /// 为空 ⇒ 不启用份额准入（接线前行为）。注册表只登记「谁还在用」，不是第二销毁
    /// 权威；份额计数不代替借用与提交证据。
    ResourceHolderRegistry<BufferTag> *buffer_holders = nullptr;

    /// 唯一的退休意图权威。**非拥有**：归 `GraphicsContext` 的值成员。
    /// 为空 ⇒ 所有受管缓冲的创建与退休一律拒绝（fail-closed）：没有权威就无法保证
    /// 析构后仍有人负责，绝不假装已释放。
    BufferLifecycleBook *buffer_lifecycle = nullptr;

    /// 测试/无设备注入的用途索引（**非拥有**）。为空时从设备属性取生产索引。
    ::hgl::render::vulkan::ResourceUseIndex *buffer_use_index = nullptr;

    /**
     * 设备属性的寿命令牌：模块在构造时（设备仍存活）取得。
     *
     * 用途索引的访问入口原先每次现取 `GetDevAttr()` 裸指针再加引用：设备在
     * 「取指针」与「加引用」之间关闭时，那段窗口没有任何寿命保证。持有令牌后，
     * `AcquireUseIndex()` 读到的控制块指针在整个模块寿命内都有效。
     */
    mutable ::hgl::render::vulkan::DeviceRuntimeLease dev_attr_lifetime;

    /// 测试专用：替代设备级静默事实位（生产始终读 `Device::IsQuiesceProven()`）。
    bool quiesce_proven_for_testing = false;
    bool quiesce_override_active    = false;

    /// 本轮泵动的真实提交凭据（只在 `PumpBufferRetirement`/`RetireXXX` 期间有效）。
    ::hgl::render::vulkan::GpuSubmissionToken pump_token;
    bool               has_pump_token = false;

    /**
     * 份额发行与退休执行的共同边界。
     *
     * 发行路径是「准入判定 → 撤销待交接占位 → 实际发行 → 复查受理」，退休路径是
     * 「数在世份额 → 判据 → 销毁」。两者若各自判定，就会出现「数到 0 → 发行成功 →
     * 销毁」的窗口：消费者拿到一份份额，缓冲却已被销毁。
     *
     * 因此发行侧**阻塞**持有本锁走完整个序列；退休执行侧用 `TryLock`：拿不到就
     * 表示同一时刻有人在发行，本次保持 Waiting，下一轮泵动再试。退休执行期间的
     * 嵌套调用（销毁载荷 → `Release` → 泵动 → 执行器）会拿不到锁而直接 Waiting，
     * 既不阻塞也不重入销毁。
     *
     * 本锁只解决「同一线程上发行与退休执行交错」。份额操作本身的归属仍按
     * `ResourceHolderRegistry` 的拥有者线程契约：发行、归还、受理、泵动都在该线程；
     * 本锁**不是**跨线程共享份额注册表的许可证（见
     * `doc/buffer-c03-closure-contract.md` §7）。
     */
    mutable hgl::Mutex share_gate;

    /// 测试同步点（见 `SetShareIssueBarrierForTesting`）；生产恒为 nullptr。
    void (*share_issue_barrier)(void *) = nullptr;
    void *share_issue_barrier_user      = nullptr;

    BufferLifecycleReport last_lifecycle_report;

    friend struct BufferManagerTestAccess;

private:

    bool IsQuiesceProven();

    /// 统一释放入口：受理意图 → 立即泵一轮 → 按身份是否失效判定结论。
    BufferReleaseStatus RequestBufferRetirement(BufferHandle handle, ::hgl::render::vulkan::BufferKind expected_kind,
                                                const char *reason);

    /// 带真实凭据的退休：同样先受理意图，再由统一执行器在当前帧凭据下推进。
    BufferRetireRing::RetireResult RetireWithCredential(BufferHandle handle,
                                                        ::hgl::render::vulkan::BufferKind expected_kind,
                                                        const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                                        const char *reason);

    /// 兼容旧路径（未在生命周期簿登记的载荷）：保持接线前的静默门控语义。
    BufferReleaseStatus LegacyRelease(BufferHandle handle, const char *reason);

    /// 统一权威：一次性完成「句柄→载荷」的类型/存活复核，避免无租约窥探扩散。
    enum class PayloadCheck : uint8
    {
        Ok = 0,
        NotAlive,
        NoPayload,
        WrongKind,
    };

    PayloadCheck InspectPayload(BufferHandle handle, ::hgl::render::vulkan::BufferKind expected_kind,
                                ::hgl::render::vulkan::BufferOwner **out_payload) const;

    /// 先预留记录容量、提交后立即登记；失败 ⇒ 回滚且不交付句柄。
    BufferHandle CommitManagedRegistration(::hgl::render::vulkan::BufferOwner *payload);

    static uint32 LiveSharesThunk(void *owner, BufferHandle handle);
    static BufferLifecycleExecute ExecuteRetireThunk(void *owner, BufferHandle handle, void *user);

    /// 取得（一次）设备属性的寿命令牌：构造时 `GraphicsContext` 尚未挂到模块上，
    /// 因此必须有第二个取得时机。
    void AcquireDeviceAttrLifetime();

    // TODO: Split into specialized sub-managers (UBO/SSBO/VBO/IBO) while keeping BufferManager as the single entry point.

protected:

    /**
     * 上下文挂接回调。
     *
     * `GraphModuleManager` 先 `new T(nullptr)` 再统一 `SetGraphicsContext(gc)`，
     * 所以模块构造期拿不到设备；设备属性的寿命令牌必须在**这一刻**补取，否则
     * `dev_attr_lifetime` 永远为空 ⇒ `HasUseIndexWiring()` 恒假 ⇒ 所有缓冲退休
     * 都退化成 `Unindexed`（没有任何在飞用途证据可用）。
     */
    void OnGraphicsContextChanged(GraphicsContext *) override;

private:

    BufferManager(GraphicsContext *);
    ~BufferManager() = default;

    friend class GraphModuleManager;

public: //Release

    /// 通用句柄释放入口：受理退休意图。`Accepted` ⇒ 责任已移交，调用方不得再次请求；
    /// `Failed` ⇒ 一字未改，责任仍在调用方（可重试）。
    BufferReleaseStatus ReleaseByHandle(BufferHandle handle, ::hgl::render::vulkan::BufferKind expected_kind,
                                        const char *reason = nullptr);

private:

    /// 裸指针释放入口：仅保留给管理器内部与测试访问器。
    /// 业务层必须使用 `ReleaseByHandle`（句柄是唯一可判定的身份）。
    BufferReleaseStatus Release(::hgl::render::vulkan::BufferOwner *buf);

public:

    /// 由 `GraphicsContext` 在模块创建后挂接句柄表（表归上下文所有）。
    void SetBufferSlots(::hgl::render::vulkan::BufferSlotMap *slots) { buffer_slots = slots; }
    ::hgl::render::vulkan::BufferSlotMap *GetBufferSlots() const { return buffer_slots; }

    /// 由 `GraphicsContext` 挂接退休环（环归上下文所有，寿命短于句柄表）。
    void SetBufferRetireRing(BufferRetireRing *ring) { buffer_retire_ring = ring; }
    BufferRetireRing *GetBufferRetireRing() const { return buffer_retire_ring; }

    /// 由 `GraphicsContext` 挂接凭据退休请求簿（簿归上下文所有）。
    void SetCredentialRetireBook(CredentialRetireBook *book) { credential_retire_book = book; }
    CredentialRetireBook *GetCredentialRetireBook() const { return credential_retire_book; }

    /// 由 `GraphicsContext` 挂接共享权益注册表（表归上下文所有）。
    ///
    /// 挂接即启用拥有者线程守卫：注册表的所有槽表访问都必须发生在挂接线程，
    /// 其他线程的发行/归还/计数会被拒绝（fail-closed），而不是产生数据竞争。
    void SetBufferHolders(ResourceHolderRegistry<BufferTag> *holders)
    {
        buffer_holders = holders;

        if (holders)
            holders->EnableOwnerThreadGuard();
    }
    ResourceHolderRegistry<BufferTag> *GetBufferHolders() const { return buffer_holders; }

    /// 由 `GraphicsContext` 挂接生命周期簿（簿归上下文所有，寿命长于本模块）。
    void SetBufferLifecycle(BufferLifecycleBook *book) { buffer_lifecycle = book; }
    BufferLifecycleBook *GetBufferLifecycle() const { return buffer_lifecycle; }

    /// 测试注入：无设备时提供用途索引；生产为空并自动取设备索引。
    void SetBufferUseIndexForTesting(::hgl::render::vulkan::ResourceUseIndex *index) { buffer_use_index = index; }

    /**
     * 当前用途索引的访问租约（C03）。无设备且未注入 ⇒ 空租约，退休侧据此
     * 保守等待。调用方不得跨调用保存 `Get()` 返回的指针。
     */
    ::hgl::render::vulkan::ResourceUseIndexAccess AcquireBufferUseIndex() const;

    /**
     * 管理侧证据访问（退休专用）。
     *
     * 与 `AcquireBufferUseIndex` 的区别：外部准入关闭后仍可用，用于身份闭入、
     * 查询与 `Forget`。仍计入索引在飞访问，控制块销毁前必须归还。
     */
    ::hgl::render::vulkan::ResourceUseIndexAccess AcquireBufferUseIndexForRetirement() const;

    /// 本模块是否接过用途索引（设备或注入）。未接线才允许 `Unindexed`。
    bool HasUseIndexWiring() const;

    /**
     * 声明该缓冲的全部用途都经过用途登记（覆盖完整）。
     *
     * 只有能证明「所有使用路径都会 RecordResourceUse」的生产者才可调用；未声明
     * 的缓冲在缺少设备级静默证明时一律不得凭一次提交凭据退休。
     */
    bool DeclareFullUseCoverage(BufferHandle handle, const char *reason);

    /**
     * 关闭该身份的新用途准入（闭入的线性化点）。
     *
     * 必须在受理退休之后调用：索引锁与用途登记共用，因此此后不会再出现
     * 「既没被看见、也无法解释」的新用途。
     *
     * @return false = 关闭没有被记录（容量不足/分配失败）。调用方必须让该身份的
     *         退休继续等待；无关身份不受影响，槽位释放后泵动会重试。无索引或
     *         无本体身份时返回 true（没有可关闭的证据域，退休侧另有保守判据）。
     */
    bool CloseUseAdmission(BufferHandle handle);

    /// 诊断/测试：按本体身份汇合用途证据（不改变任何状态）。
    ::hgl::render::vulkan::UseIndexVerdict QueryBufferUseEvidence(BufferHandle handle, ::hgl::render::vulkan::UseIndexReport &out) const;

    /// 测试专用：显式设定「设备级静默已证明」事实位。生产代码不得调用。
    void SetQuiesceProvenForTesting(const bool proven)
    {
        quiesce_proven_for_testing = proven;
        quiesce_override_active    = true;
    }

    /**
     * 测试专用同步点：份额发行在「准入通过、尚未实际发行」之间调用一次。
     *
     * 这正是「发行与退休」可能交错的唯一窗口。生产不设置（默认 nullptr），
     * 不改变任何语义。回调里**不得**再调用本管理器。
     */
    void SetShareIssueBarrierForTesting(void (*fn)(void *), void *user)
    {
        share_issue_barrier      = fn;
        share_issue_barrier_user = user;
    }

    /// 发行一份共享使用权益。未挂注册表 / 句柄无效 / 容量不足 / 身份已待交接 ⇒ false，
    /// 不改变任何计数（out_share 保持原状）。
    bool AcquireBufferShare(BufferHandle handle, ResourceHolderShare<BufferTag> &out_share);

    /// 该身份是否仍有在世份额（全局退休的准入判据）。未挂注册表 ⇒ false。
    bool HasLiveBufferShares(BufferHandle handle) const;

    // ── GeometryBufferAllocator（下层契约；见 inc/hgl/render/vulkan/GeometryBufferAllocator.h）──
    // 方法名刻意与既有 CreateVertexAttribBuffer/CreateIndexBuffer/Release 区分：本类同时继承 GraphModule
    // 与契约，同名会让 `this->X()` 产生重载歧义。实现全部转发到既有入口，语义不变。

    ::hgl::render::vulkan::Device * GetAllocatorDevice() override { return GetDevice(); }

    ::hgl::render::vulkan::VertexAttribBuffer * CreateAllocatorVertexAttribBuffer(VkFormat format, uint32_t vertex_count,
                             const std::source_location &loc) override
    { return CreateVertexAttribBuffer(format, vertex_count, nullptr, ::hgl::render::vulkan::SharingMode::Exclusive, loc); }

    BufferHandle CreateAllocatorIndexBuffer(::hgl::render::vulkan::IndexType index_type, uint32_t index_count, const void *data,
                                    const std::source_location &loc) override
    { return CreateIndexBuffer(index_type, index_count, data, ::hgl::render::vulkan::SharingMode::Exclusive, loc); }

    ::hgl::render::vulkan::VertexAttribBuffer * CreateAllocatorNamedVertexAttribBuffer(const AnsiString &name, VkFormat format, uint32_t vertex_count,
                                  const void *data, ::hgl::render::vulkan::BufferAllocPolicy policy,
                                  const std::source_location &loc) override
    { return CreateVertexAttribBuffer(::hgl::render::vulkan::ObjectNameBuilder(name), format, vertex_count, data, policy, ::hgl::render::vulkan::SharingMode::Exclusive, loc); }

    ::hgl::render::vulkan::BufferBorrow BorrowAllocatorIndexBuffer(BufferHandle handle) override { return BorrowIBO(handle); }

    /// true = 责任已移交（Released/Accepted），调用方可以放弃句柄；
    /// false = 一字未改，句柄仍由调用方承担（不得静默丢弃）。
    bool ReleaseAllocatorIndexBuffer(BufferHandle handle) override
    { return ReleaseIBO(handle) != BufferReleaseStatus::Failed; }

    void ReleaseAllocatedBuffer(::hgl::render::vulkan::BufferOwner *buffer) override
    {
        if (buffer) Release(buffer);
    }

public:

    void Release() override
    {
        // IBO/VertexAttribBuffer 走句柄表 + 退休环：这里没有完成预言机可用（模块析构时上传队列可能
        // 已经先亡），所以只泵「无需 GPU 凭据」的那部分 —— 借用已归还的静默项。
        // 带凭据的记录由 GraphicsContext 在静默点用真实预言机泵；泵不掉的如实报告。
        PumpIBORetirement(nullptr);

        // 句柄表泄漏只**如实报告**，不在这里偷偷清空：句柄表的关闭由 GraphicsContext
        // 的准入关闭承担，模块析构里再加一层兜底就把违约证据抹掉了。
        if (buffer_slots)
        {
            const uint32 alive = buffer_slots->GetStats().live_count;
            if (alive != 0)
            {
                MLogWarningF(ECSCore,"[BufferManager::Release] WARNING: Found {} undestroyed buffers in the handle map.", alive);
            }
        }

        if (buffer_retire_ring)
        {
            const uint32 pending = buffer_retire_ring->PendingRetirementCount();
            const uint32 waiting_borrow = buffer_retire_ring->WaitingBorrowCount();

            if (pending != 0 || waiting_borrow != 0)
            {
                MLogWarningF(ECSCore,"[BufferManager::Release] WARNING: {} retirement records and {} borrow waits remain unconverged.",
                            pending, waiting_borrow);
            }
        }

        if (buffer_lifecycle)
        {
            const uint32 lifecycle_pending = buffer_lifecycle->PendingCount();

            if (lifecycle_pending != 0)
            {
                MLogWarningF(ECSCore,"[BufferManager::Release] WARNING: {} lifecycle retirement intents remain unconverged.",
                            lifecycle_pending);
            }
        }

        // 不在这里检查 device->GetTrackedObjectCount()：BufferManager 只是模块树的一环，
        // 此时 TextureManager / ShaderProgramManager / RenderPassManager 以及设备关闭
        // 闸门保活的提交环 fence、显存池 Chunk 仍合法在册。设备级存活由
        // Device::~Device() 在追踪器与显存池拆除后统一判定；这里只报告本模块责任。
    }

public: // VertexAttribBuffer/VAO

    ::hgl::render::vulkan::VertexAttribBuffer *CreateVertexAttribBuffer(VkFormat format, uint32_t count, const void *data, ::hgl::render::vulkan::BufferAllocPolicy policy, ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    ::hgl::render::vulkan::VertexAttribBuffer *CreateVertexAttribBuffer(const ::hgl::render::vulkan::ObjectNameBuilder &name, VkFormat format, uint32_t count, const void *data, ::hgl::render::vulkan::BufferAllocPolicy policy, ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    ::hgl::render::vulkan::VertexAttribBuffer *CreateVertexAttribBuffer(VkFormat format, uint32_t count, const void *data, ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()) { return CreateVertexAttribBuffer(format, count, data, ::hgl::render::vulkan::BufferAllocPolicy::Auto, sm, loc); }
    ::hgl::render::vulkan::VertexAttribBuffer *CreateVertexAttribBuffer(VkFormat format, uint32_t count, ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()) { return CreateVertexAttribBuffer(format, count, nullptr, ::hgl::render::vulkan::BufferAllocPolicy::Auto, sm, loc); }

public: // Buffer creation methods

    #define BUFFER_MANAGER_CREATE_FUNC(name)  ::hgl::render::vulkan::Buffer *Create##name(const AnsiString &buf_name, VkDeviceSize size, void *data, ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());   \
                                              ::hgl::render::vulkan::Buffer *Create##name(const AnsiString &buf_name, VkDeviceSize size, ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()) { return Create##name(buf_name, size, nullptr, sm, loc); }

    BUFFER_MANAGER_CREATE_FUNC(UBO)
    BUFFER_MANAGER_CREATE_FUNC(SSBO)
    BUFFER_MANAGER_CREATE_FUNC(INBO)

    #undef BUFFER_MANAGER_CREATE_FUNC

public: // Index Buffer creation（句柄入口）

    /**
     * 创建并登记一条 IBO。**唯一所有权**在 `buffer_slots` 指向的句柄表里。
     *
     * 失败（无设备 / 无表 / 类型不支持 / count==0 / GPU 分配失败 / 登记预留或提交失败）
     * 一律返回无效句柄，且**不留半登记**：已创建的 GPU 缓冲会被就地销毁，
     * 槽位身份与计数一字未动。
     *
     * 旧的裸指针 `CreateIndexBuffer` 家族与 `CreateIndexBuffer8/16/32` 便捷重载已随本次改造删除
     * （后三者要么零调用者，要么走 `IndexBuffer::IsSupport` 明确拒绝的 U8/U16）。
     */
    BufferHandle CreateIndexBuffer(const ::hgl::render::vulkan::ObjectNameBuilder &name, ::hgl::render::vulkan::IndexType index_type, uint32_t count, const void *data, ::hgl::render::vulkan::BufferAllocPolicy policy, ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    BufferHandle CreateIndexBuffer(::hgl::render::vulkan::IndexType index_type, uint32_t count, const void *data, ::hgl::render::vulkan::BufferAllocPolicy policy, ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    BufferHandle CreateIndexBuffer(::hgl::render::vulkan::IndexType index_type, uint32_t count, const void *data, ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()) { return CreateIndexBuffer(index_type, count, data, ::hgl::render::vulkan::BufferAllocPolicy::Auto, sm, loc); }
    BufferHandle CreateIndexBuffer(::hgl::render::vulkan::IndexType index_type, uint32_t count, ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()) { return CreateIndexBuffer(index_type, count, nullptr, sm, loc); }

    /// 取带租约的 IBO 借用（RAII）。句柄失效 / 载荷不是 IBO ⇒ 空借用。
    ::hgl::render::vulkan::BufferBorrow BorrowIBO(BufferHandle handle);

    // 无租约窥探入口 `ResolveIBO` 已删除：它零调用者，却是 buffer_slots 上唯一
    // 会累加 GetUnleasedPeekCount() 的生产入口。取 IBO 一律走 BorrowIBO（带租约）。

    /// 由 IBO 反查句柄；不在表中返回无效句柄。
    BufferHandle HandleOfIBO(const ::hgl::render::vulkan::IndexBuffer *buf) const;

    /**
     * 无凭据释放入口。
     *
     * 与旧实现的区别：**不再因份额/未静默而丢弃请求**。请求先被生命周期簿可靠
     * 受理，随后尝试当轮执行；执行需要设备级静默证明或真实提交凭据，两者都没有
     * 时保持 `Accepted`（身份仍有效、禁止新份额），由帧边界/关闭泵推进。
     *
     * `Released` = 身份已失效并把载荷交给退休环（物理销毁可能仍等借用/证据）；
     * `Accepted` = 已受理、身份仍有效；`Failed` = 一字未改，责任仍在调用方。
     */
    BufferReleaseStatus ReleaseIBO(BufferHandle handle);

    /**
     * 带提交凭据的退休：身份立即失效，载荷等 GPU 完成证明后由授权表销毁。
     *
     * `token` 必须是**最后一次写这块缓冲**的真实提交凭据（禁止提交后重新组装）。
     * 无凭据 / 凭据不属于已登记队列 / 容量不足 ⇒ 拒绝且什么都没变，可重试。
     */
    BufferRetireRing::RetireResult RetireIBO(BufferHandle handle,
                                             const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                             const char *reason = nullptr);

    /**
     * 泵一次生命周期簿与退休环（IBO/VertexAttribBuffer/Device 共用）。
     *
     * 顺序：先清死身份的待交接记录 → 推进生命周期簿（份额/依赖/证据）→ 泵退休环。
     * `token` 可为空：为空时执行器只接受「设备级静默已证明」这一种免凭据依据。
     *
     * @return 本次物理销毁条数（不是受理条数）
     */
    uint32 PumpBufferRetirement(const ::hgl::render::vulkan::GpuSubmissionToken *token,
                                const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);

    /// 兼容入口：无凭据泵（关闭期/模块析构使用）。
    uint32 PumpIBORetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle)
    { return PumpBufferRetirement(nullptr, oracle); }

    /// 仍在等 GPU 完成证明的退休记录数（本环来源）。
    uint32 PendingIBORetirementCount() const;

    /// 仍在等 CPU 借用归还的退休项数。
    uint32 WaitingIBOBorrowCount() const;

    /// 退休环统计（诊断/验收对账）。环未挂接时返回全零。
    BufferRetireRing::Stats GetIBORetireStats() const;

    /**
     * 诊断：把每条仍未收敛的生命周期记录连同它的用途裁决拼进 `out`。
     *
     * 关闭被阻塞时用它回答「到底是谁在挡」——只读、不改任何状态。裁决取自
     * 退休侧索引访问（与执行器同一口径），因此报告的原因与执行器判定一致。
     */
    void DescribePendingLifecycleBlockers(AnsiString &out) const;

public: // VertexAttribBuffer 句柄入口（与 IBO 共用同一张表和同一个退休环）

    /// 取带租约的 VertexAttribBuffer 借用（RAII）。句柄失效 / 载荷不是 VertexAttribBuffer ⇒ 空借用。
    ::hgl::render::vulkan::BufferBorrow BorrowVertexAttribBuffer(BufferHandle handle);

    /// 释放 VertexAttribBuffer（语义同 ReleaseIBO：受理意图优先，证据不足时保持 Accepted）。
    BufferReleaseStatus ReleaseVertexAttribBuffer(BufferHandle handle);

    /// 带提交凭据的 VertexAttribBuffer 退休（语义同 RetireIBO）。
    BufferRetireRing::RetireResult RetireVertexAttribBuffer(BufferHandle handle,
                                             const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                             const char *reason = nullptr);

public: // Buffer（UBO/SSBO/INBO）句柄入口（与 IBO/VertexAttribBuffer 共用同一张表和同一个退休环）

    /// 取带租约的 Buffer 借用（RAII）。句柄失效 / 载荷不是 Device ⇒ 空借用。
    ::hgl::render::vulkan::BufferBorrow BorrowDeviceBuffer(BufferHandle handle);

    /// R1：只读诊断当前受管载荷的 BufferKind（不产生借用/租约）。失效或非受管返回 false。
    bool QueryBufferKind(BufferHandle handle, ::hgl::render::vulkan::BufferKind &out_kind) const;

    /// 释放 Buffer（语义同 ReleaseIBO：受理意图优先，证据不足时保持 Accepted）。
    BufferReleaseStatus ReleaseDeviceBuffer(BufferHandle handle);

    /// 带提交凭据的 Buffer 退休（语义同 RetireIBO）。
    BufferRetireRing::RetireResult RetireDeviceBuffer(BufferHandle handle,
                                                      const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                                      const char *reason = nullptr);

    /**
     * Device 家族门控访问面（rh4-buffer-family-device-access）。
     *
     * 消费者不再直接拿 `Buffer*` 调 Map/Write/GetBufferDeviceAddress：
     * 一律先借句柄，借用成功才铸出自校验值。缓冲销毁或同址重建后，
     * 旧 `BufferAddress::Resolve()` 给 0、旧 `MappedWindow::Resolve()` 给 nullptr，
     * 消费者无法把死地址/死指针交给 GPU 或写入已释放内存。
     */

    /// 铸出 BDA 自校验值。借用失败或设备不支持 BDA 时返回空值（Resolve()==0）。
    ::hgl::render::vulkan::BufferAddress       GetDeviceBufferAddress(BufferHandle handle);

    /// 铸出映射窗口自校验值。借用失败时返回空值（Resolve()==nullptr）。
    /// 映射本身持续到 UnmapDeviceBuffer；令牌保证销毁后 Resolve() 立刻失效。
    ::hgl::render::vulkan::MappedWindow        MapDeviceBuffer(BufferHandle handle, VkDeviceSize start, VkDeviceSize size);

    /// 解除映射。借用失败时静默无操作（缓冲已死，映射随销毁自动失效）。
    void                UnmapDeviceBuffer(BufferHandle handle);

    /// 门控写入。借用失败返回 false；成功路由到 Buffer::Write。
    bool                WriteDeviceBuffer(BufferHandle handle, const void *ptr, uint32_t start, uint32_t size);

    /// 门控 VkBuffer 取值（供 barrier / FillBuffer 等命令录制）。
    /// 借用失败返回 VK_NULL_HANDLE；调用方不得缓存返回值跨帧。
    VkBuffer            GetDeviceVkBuffer(BufferHandle handle);

    /// 16B 对齐校验版 BDA（buffer_reference_align=16 承诺）。
    ::hgl::render::vulkan::BufferAddress       GetDeviceBufferAddressAligned16(BufferHandle handle);

public: // Indirect 家族门控访问（BufferKind::Indirect 类型守卫）

    /// 借用 Indirect 缓冲。类型不匹配或句柄失效返回空借用。
    ::hgl::render::vulkan::BufferBorrow        BorrowIndirectBuffer(BufferHandle handle);

    /// 门控 VkBuffer 取值（供 FillBuffer / barrier / ReadbackBuffer）。
    /// 借用失败返回 VK_NULL_HANDLE；调用方不得缓存返回值跨帧。
    VkBuffer            GetIndirectVkBuffer(BufferHandle handle);

    /// 16B 对齐 BDA（Indirect 缓冲同样承诺 buffer_reference_align=16）。
    ::hgl::render::vulkan::BufferAddress       GetIndirectBufferAddressAligned16(BufferHandle handle);

public: // Buffer 通用句柄工厂（任意 usage，供 cull/streaming 等外部消费者）

    /**
     * 创建并登记一条任意 usage 的 Buffer，返回句柄。
     * 失败（无设备/无表/GPU 分配失败/登记失败）返回无效句柄，不留半登记。
     * 所有权归 buffer_slots；销毁走 ReleaseDeviceBuffer / RetireDeviceBuffer。
     */
    BufferHandle CreateDeviceBuffer(const ::hgl::render::vulkan::ObjectNameBuilder &name,
                                    ::hgl::render::vulkan::BufferUsageFlags usage,
                                    VkDeviceSize size,
                                    const void *data,
                                    ::hgl::render::vulkan::BufferAllocPolicy policy,
                                    ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive);

    BufferHandle CreateDeviceBuffer(::hgl::render::vulkan::BufferUsageFlags usage,
                                    VkDeviceSize size,
                                    const void *data,
                                    ::hgl::render::vulkan::BufferAllocPolicy policy,
                                    ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive)
    { return CreateDeviceBuffer(::hgl::render::vulkan::ObjectNameBuilder("Buffer"), usage, size, data, policy, sm); }

    BufferHandle CreateDeviceBuffer(::hgl::render::vulkan::BufferUsageFlags usage,
                                    VkDeviceSize size,
                                    ::hgl::render::vulkan::BufferAllocPolicy policy,
                                    ::hgl::render::vulkan::SharingMode sm = ::hgl::render::vulkan::SharingMode::Exclusive)
    { return CreateDeviceBuffer(::hgl::render::vulkan::ObjectNameBuilder("Buffer"), usage, size, nullptr, policy, sm); }

    /**
     * 登记一条外部创建的缓冲（如 Device 类型化工厂的产物）。
     * 所有权移交 buffer_slots；销毁走 Release / ReleaseDeviceBuffer。
     * 失败返回无效句柄，不销毁载荷（调用方仍持有所有权）。
     */
    BufferHandle RegisterDeviceBuffer(::hgl::render::vulkan::BufferOwner *buf);

};//class BufferManager

}//namespace hgl::scene
