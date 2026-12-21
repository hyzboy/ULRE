#pragma once

#include<hgl/common/RenderOptions.h>   // 编译期开关台帐（§2：HGL_VK_DESCRIPTOR_POOL_FALLBACK）
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/String.h>
#include<hgl/type/RectScope.h>
#include<hgl/platform/Window.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/contracts/ShaderBufferContract.h>   // ShaderBufferDesc：LogCreateBufferBegin 的参数类型
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/VKDeviceClose.h>
#include<hgl/sync/Atomic.h>
#include<hgl/render/vulkan/VKSwapchain.h>
#include<hgl/render/vulkan/VKShaderModuleMap.h>
#include<hgl/render/contracts/DescriptorSetTypeDef.h>
#include<hgl/render/vulkan/VKObjectNameBuilder.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/sync/Mutex.h>
#include<typeinfo>
#include<type_traits>
#include<utility>
#include<unordered_map>
#include<source_location>
#include<ostream>
#include<string>
#include<vector>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{
class IndirectDispatchBuffer;
class IndirectMeshTaskBuffer;
class StagedBuffer;
class GPUBuffer;
class ComputePipeline;
class ComputeCmdBuffer;
class ShaderProgram;
class Texture;
class Fence;
class Queue;
class ReadbackRetirementBook;
class Semaphore;
class DeviceMemoryPool;


class Device
{
    OBJECT_LOGGER

    DeviceRuntimeState *attr;
    DeviceMemoryPool *memory_pool = nullptr;
    bool draw_phase_active = false;

    /* ── R2-B：设备关闭仲裁状态 ──────────────────────────────────────────
     * close_report_ 缓存最后一次仲裁结果：Close() 因此天然可重入
     * （已达终态时直接返回同一份报告，不再重复走一遍阶段）。
     */
    DeviceCloseReport close_report_;
    bool dependents_destroyed = false;
    /// 跨重试保留的前序阶段事实：Blocked 之后重试不得假装这些阶段尚未发生。
    bool resources_retired    = false;
    bool domains_closed       = false;
    /// 预检门（`PrepareCloseGate`）已完成：后续完整关闭不再重复静默/排空。
    bool use_index_gate_done_ = false;
    hgl::atom_bool device_lost_flag{false};
    hgl::atom_bool admissions_open_flag{true};

    /// R2-C：`CloseQuiesce()` 成功后的单调事实位（全设备唯一静默点已越过）。
    hgl::atom_bool quiesce_proven_flag{false};

    /// R2-C：设备侧准入关闭后被拒绝的新建次数
    hgl::atom_uint32 refused_admissions{0};

    /// R2-C：挂靠到本设备关闭状态机的依赖树（`GraphicsContext` 等）。
    /// 有序数组而非集合：贡献者数量是个位数，且日志需要稳定的输出顺序。
    ValueArray<IDeviceCloseContributor *> close_contributors;
    /// Contributors whose GPU resources retire before, but whose modules must
    /// survive until, the management-access seal.
    ValueArray<IDeviceCloseContributor *> post_seal_contributors;

    /// rh6-readback：帧外读回专用的持久托管提交 wrapper（懒创建，绑定图形物理队列）。
    /// 读回提交由此进入 SubmissionTracker 三段式记录，完成判定走 token 证据而非自持 fence。
    /// 生命周期：必须早于 `DeviceRuntimeState`（含 tracker）销毁 —— 由 `CloseDestroyDependents` 负责。
    Queue *readback_queue = nullptr;
    mutable Mutex readback_queue_mutex;

    /// L3-1a：本设备独享的读回退休账本（懒创建）。容量/收割/关闭清空都只作用于本设备。
    ReadbackRetirementBook *readback_retirement = nullptr;
    std::vector<GPUBuffer*> gpu_buffer_registry;  // All Layer2 buffers, iterated by ECS UploadSystem

    struct ObjectDebugRecord
    {
        AnsiString name;
        std::string file;
        std::string function;
        uint32_t line = 0;
        uint32_t stack_depth = 0;

        /// 旧 ObjectTracker::SourceLocation 的本地替代（栈采集暂未启用，保留结构以便后续接入）
        struct StackFrame
        {
            const char *file     = nullptr;
            uint32_t    line     = 0;
            uint32_t    column   = 0;
            const char *function = nullptr;
        };

        StackFrame stack[64];
    };

    struct ObjectKey
    {
        VkObjectType type = VK_OBJECT_TYPE_UNKNOWN;
        uint64_t handle = 0;

        bool operator==(const ObjectKey &other) const
        {
            return type == other.type && handle == other.handle;
        }
    };

    struct ObjectKeyHash
    {
        size_t operator()(const ObjectKey &key) const
        {
            return std::hash<uint64_t>{}(key.handle) ^ (static_cast<size_t>(key.type) << 1);
        }
    };

    std::unordered_map<ObjectKey, ObjectDebugRecord, ObjectKeyHash> tracked_objects;

private:

    friend class DeviceCreator;

    Device(DeviceRuntimeState *da);

public:

    /**
     * 测试访问器：由测试目标在自己的编译单元定义，借用友元取得私有构造。
     *
     * 不再提供 `#ifdef _DEBUG` 的公开工厂：那会让 Debug/Release 的类定义不同
     * （ODR 不一致），并让 Release 测试目标直接编译失败。生产代码看不到任何
     * 可调用的构造入口。
     */
    friend struct ::hgl::render::vulkan::VulkanDeviceTestAccess;

    virtual ~Device();

    operator    VkDevice                                ()      {return attr->device;}
                DeviceRuntimeState *     GetDevAttr          ()      {return attr;}

    const       Surface *     GetSurface          ()const {return attr->surface;}
                VkDevice            GetDevice           ()const {return attr->device;}
    const       PhysicalDevice *   GetPhyDevice        ()const {return attr->physical_device;}

                VkPipelineCache     GetPipelineCache    ()      {return attr->pipeline_cache;}

    const       VkFormat            GetSurfaceFormat    ()const {return attr->surface_format.format;}
    const       VkColorSpaceKHR     GetColorSpace       ()const {return attr->surface_format.colorSpace;}
                uint32_t            GetGraphicsFamilyIndex()const {return attr->graphics_family_index;}
                uint32_t            GetTransferFamilyIndex()const {return attr->transfer_family_index;}
                VkQueue             GetGraphicsQueue    ()      {return attr->graphics_queue;}
                VkQueue             GetTransferQueue    ()      {return attr->transfer_queue;}
                VkCommandPool       GetTransferCommandPool()const{return attr->transfer_cmd_pool;}

                bool                SupportDrawIndirectCount()const {return attr && attr->cmd_draw_mesh_tasks_indirect_count != nullptr;}
                bool                SupportFillModeNonSolid()const {return attr && attr->fill_mode_non_solid;}
                bool                SupportWireframeRaster()const {return attr && attr->fill_mode_non_solid && attr->cmd_set_polygon_mode != nullptr;}
                bool                IsDescriptorBufferActive()const {return attr && attr->use_descriptor_buffer;}
#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
                VkDescriptorPool    GetDescriptorPool   ()const {return attr ? attr->desc_pool : VK_NULL_HANDLE;}
#endif

                /// Wait for all submitted work. Device loss is treated as quiescent for retirement.
                bool                WaitIdle            ()const;
                /// Exact result for callers that must not continue rendering after device loss.
                VkResult            WaitIdleResult      ()const;

                /// 设备级提交追踪器（R1）。raw 队列路径必须用它取 `QueueSyncGuard`，
                /// 使未追踪的提交/排空与 tracker 管理的提交在同一物理 `VkQueue` 上互斥（§5.2-4）。
                SubmissionTracker * GetSubmissionTracker  ()const {return attr ? attr->submission_tracker : nullptr;}

public: //R2-B 设备关闭仲裁（方案 A §4.4 / §4.6）

    /**
     * 真实所有者驱动的显式关闭：按 §3.1 权威次序推进整套阶段并返回可审计结果。
     *
     * - 可重入：已达终态（`Closed`/`DeviceLostFinalized`）时返回缓存的同一份报告，
     *   不会重复拆除；`Blocked`/`Error` 后可再次调用继续推进。
     * - `Blocked` / `Error` 时**不销毁任何东西**（含 Vk 句柄与被拥有对象），
     *   由宿主决定后续处置（O1=`leak_and_report`）。
     * - 与析构的关系：析构不再是安全机制（§5 护栏），未 `Close` 即析构只会被
     *   记为错误并走兜底终态拆除。
     */
                DeviceCloseReport   Close               (const DeviceClosePolicy &policy = DeviceClosePolicy::Default());

                /**
                 * 预检门：只推进到「用途索引准入关闭 + CPU 访问者排空」为止，不退休资源、
                 * 不清域、不拆依赖。
                 *
                 * 宿主必须在退休资源与拆除依赖树**之前**调用它：失败时关闭的全部后续阶段
                 * 都没有发生，满足「排空失败即零销毁」；成功后完整 `Close()` 跳过重复静默。
                 */
                DeviceCloseReport   PrepareCloseGate    (const DeviceClosePolicy &policy = DeviceClosePolicy::Default());

                /**
                 * 退休期结束：关闭管理侧证据访问并排空在飞访问。
                 *
                 * 宿主在**退休完全部资源之后、销毁任何访问者依赖的对象之前**调用；
                 * 成功返回 `RetirementSealed`（非终态），失败返回 Blocked 且不得销毁。
                 * 幂等。
                 */
                DeviceCloseReport   SealRetirementAccess(const DeviceClosePolicy &policy = DeviceClosePolicy::Default());

    const       DeviceCloseReport & GetCloseReport      ()const {return close_report_;}
                bool                IsDeviceClosed      ()const {return close_report_.IsTerminalSuccess();}
                bool                IsUseIndexGatePrepared()const{return use_index_gate_done_;}

    /// 设备丢失事实位：由队列/等待路径在拿到 `VK_ERROR_DEVICE_LOST` 时置位（幂等）。
                void                NotifyDeviceLost    (VkResult res);

    /// 设备是否已丢失：原子位为真，**或** tracker 已把某些环判为丢失    /// （存在位于丢失环上的记录）。后者让 Close() 能识别「只由队列/ fence 观测到」
    /// 的丢失证据，而不必要求每个观测点都显式通知设备。
                bool                IsDeviceLost        ()const;

    /// 设备侧准入位（R2-B 只提供事实与闸位；上下文侧闸门接入在 R2-C/R2-D）。
                bool                AreAdmissionsOpen   ()const {return admissions_open_flag.load();}

    /**
     * R2-C：设备侧准入检查（不依赖上下文的路径用这个，例如 `GeometryCreater`
     * 与各类离线工具）。拒绝时计数并只记一条 Verbose，避免逐帧重复的入口刷日志。
     *
     * 恒 `true` 的情形：设备未进入关闭流程（准入位仍开着）——因此从不 `Close()`
     * 的宿主与工具行为完全不变。
     */
                bool                AdmissionsAllowed   (const char *what);

    /// 准入关闭后被拒绝的新建尝试数（`Close()` 报告与析构兜底审计用）
                uint32_t            GetRefusedAdmissionCount()const {return refused_admissions.load();}

    /**
     * R2-C：依赖树挂靠登记（幂等；`GraphicsContext::Initialize` 注册、`Close` 内注销）。
     *
     * 设备的 `StopProducers` / `RetireResources` 阶段会调用这些贡献者，因此
     * 「谁停了生产者、谁退休了资源」在 `[CLOSE]` 日志里可枚举，而不是靠约定。
     * 次序（N6，R2-E）：`StopProducers` 按**注册序**（停生产者与依赖方向无关）；
     * `RetireResources` 按**逆注册序（LIFO）**——注册序是「先基座、后依赖」，
     * 而退休必须反过来（先还依赖、再拆基座），否则依赖方还在借基座的资源。
     */
                void                RegisterCloseContributor    (IDeviceCloseContributor *c);
                void                UnregisterCloseContributor  (IDeviceCloseContributor *c);
                uint32_t            GetCloseContributorCount    ()const {return static_cast<uint32_t>(close_contributors.GetCount());}

    /**
     * R2-C：只读采样「能否退休 GPU 依赖对象」的裁决（不做任何 Vk 调用、不推进状态）。
     *
     * 证据来源是提交追踪器与设备级事实位，判定规则本身是纯函数
     * `EvaluateDeviceRetire()`（可台架逐条覆盖）。上层依赖树（`GraphicsContext`）
     * 只在这个裁决为 `can_retire` 时才允许释放 GPU 依赖对象。
     */
                DeviceRetireVerdict SampleRetireVerdict () const;

    /// R2-C：`CloseQuiesce()` 成功后置位（单调）。析构兜底据此跳过重复静默。
                bool                IsQuiesceProven     ()const
                {
                    if(!quiesce_proven_flag.load())
                        return false;

                    // 静默之后仍允许提交时，旧静默不能作为退休依据。追踪器已
                    // 销毁（attr 为空）时不可能再有新提交，事实位继续有效。
                    return !attr || attr->submit_epoch.load()==attr->quiesce_epoch.load();
                }

public: //R2-B 关闭阶段实现（由 VulkanDeviceCloseHooks 转调；宿主在退休上下文之前
                 //推进 StopAdmissions→ResolveRecorded→DrainSubmitted→Quiesce，见 AppFramework::Close）

                /// 各阶段一次只做一件事、且必须是有界操作（§3.3-5）。
                /// 约定：返回 false 时必须填 `io.reason`；涉及 Vk 返回值时填 `io.vk_result`。
                            bool                CloseStopAdmissions     (DeviceCloseReport &io);
                            bool                CloseStopProducers      (DeviceCloseReport &io);
                            bool                CloseResolveRecorded    (DeviceCloseReport &io);
                            bool                CloseDrainSubmitted     (const DeviceClosePolicy &policy,DeviceCloseReport &io);
                            bool                CloseDrainSubmitAdmissions(const DeviceClosePolicy &policy,DeviceCloseReport &io);
                            bool                CloseQuiesce            (DeviceCloseReport &io);
                            bool                CloseRetireResources    (DeviceCloseReport &io);
                            bool                CloseCloseDomains       (DeviceCloseReport &io);
                            bool                CloseSealUseIndex       (const DeviceClosePolicy &policy,DeviceCloseReport &io);
                            bool                CloseDrainUseIndex      (const DeviceClosePolicy &policy,DeviceCloseReport &io);
                            bool                CloseDestroyDependents  (DeviceCloseReport &io);
                            bool                CloseDestroyDevice      (DeviceCloseReport &io);
                            /// 设备丢失终态出口：允许强制关闭 tracker，但仍要求索引已排空。
                            bool                CloseDestroyDeviceOnLost(DeviceCloseReport &io);

                            void                CloseSampleResidual     (DeviceCloseReport &io) const;

#ifdef _DEBUG
                DebugUtils *        GetDebugUtils       (){return attr->debug_utils;}
#endif//_DEBUG

                static Device *FromDevice         (VkDevice device);

    /**
     * B-2（R2-F）：进程内**活动设备**枚举 —— 「漏网宿主」必须可发现，不能只靠约定。
     *
     * 口径：只统计尚未析构的 `Device`（`g_device_map` 的键集）。宿主若既不
     * `Close()` 也不销毁设备（O1=`leak_and_report` 的有意保活形态），它仍然出现在这里，
     * 因此 `CountUnclosedLiveDevices()>0` 就是「存在未走完仲裁的设备」的可断言事实。
     *
     * 线程约束与 `FromDevice` 相同：设备创建/销毁都在主线程，映射表无锁。
     */
                static uint32_t     GetLiveDeviceCount      ();
                static uint32_t     CountUnclosedLiveDevices();
                /// 逐个 GLogError 记账未达终态的活设备（`tag` 标识调用方），返回其数量
                static uint32_t     ReportUnclosedLiveDevices(const char *tag);

                void                TrackObject         (VkObjectType type, uint64_t handle, const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());
                void                TrackObjectWithoutLocation(VkObjectType type, uint64_t handle, const ObjectNameBuilder &name);
                void                UntrackObject       (VkObjectType type, uint64_t handle);
                size_t              GetTrackedObjectCount()const{return tracked_objects.size();}
                void                DumpTrackedObjects  ()const;

                void                TrackBuffer         (BufferOwner *buf, const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());

                /**
                 * 缓冲载荷的**交付门**：没有本体身份的载荷不得出厂。
                 *
                 * 身份在 `BufferOwner` 构造时登记；失败只可能来自域耗尽/容量/内存不足。
                 * 此时若把对象交给调用方，它会被用途账本按 `identity-empty` 拒绝，
                 * 表现成「上传/compute/间接绘制整条静默失效」，比创建直接失败更难查。
                 * 因此这里在登记设备台账之前判定：失败即销毁载荷（含 staged/rebar
                 * 资源，由 `BufferOwner` 析构完成）并返回 nullptr。
                 *
                 * 所有返回 `BufferOwner` 派生的工厂都必须经本函数出厂。
                 */
                template<typename T>
                T *AdmitBufferPayload(T *payload, const ObjectNameBuilder &name,
                                      const std::source_location &loc = std::source_location::current())
                {
                    if (!payload)
                        return nullptr;

                    if (!payload->HasObjectIdentity())
                    {
                        MLogErrorF(ECSCore,"[Device] 缓冲本体身份登记失败，拒绝出厂：{}",
                                  name.base_name[0] ? name.base_name : "Buffer");
                        BufferLifecycleAccess::Destroy(payload);
                        return nullptr;
                    }

                    TrackBuffer(payload, name, loc);
                    return payload;
                }
                void                TrackTexture        (Texture *tex, const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());

public: //ShaderModule 内容 hash 注册表（pipeline 缓存键身份，禁用手柄值——见 D2）

                void                RegisterShaderModuleHash  (VkShaderModule module, uint64_t content_hash);
                void                UnregisterShaderModuleHash(VkShaderModule module);
                uint64_t            GetShaderModuleHash       (VkShaderModule module)const;

private:

                std::unordered_map<uint64_t, uint64_t>  shader_module_hashes;          ///< key = (uint64_t)VkShaderModule
                mutable Mutex                     shader_module_hashes_mutex;

public:

                bool                Resize              (const VkExtent2D &);
                bool                Resize              (const uint32_t &w,const uint32_t &h)
                {
                    VkExtent2D extent={w,h};

                    return Resize(extent);
                }

private:
    DeviceMemory *  CreateMemoryInternal(const VkMemoryRequirements &,const MemoryPropertyFlags properties,VkMemoryAllocateFlags alloc_flags, const ObjectNameBuilder &name, const std::source_location &loc, bool is_image);

public: //内存相关

    DeviceMemoryPool * GetMemoryPool() const { return memory_pool; }

    DeviceMemory *  CreateMemory(const VkMemoryRequirements &,const MemoryPropertyFlags properties, const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());
    DeviceMemory *  CreateMemory(const VkMemoryRequirements &,const MemoryPropertyFlags properties,VkMemoryAllocateFlags alloc_flags, const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());
    DeviceMemory *  CreateMemory(VkImage,const MemoryPropertyFlags flag=MemoryPropertyFlagBits::eDeviceLocal, const ObjectNameBuilder &name = ObjectNameBuilder("ImageMemory"), const std::source_location &loc = std::source_location::current());
    DeviceMemory *  CreateMemory(const VkMemoryRequirements &req, MemoryUsage usage, const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current(), const VkMemoryAllocateFlags alloc_flags = 0);

    void SetDrawPhaseActive(bool active) { draw_phase_active = active; }
    bool IsDrawPhaseActive() const { return draw_phase_active; }

    // ---- GPUBuffer Registry (used by RenderBufferUploadSystem) ----
    void RegisterGPUBuffer  (GPUBuffer *buf);
    void UnregisterGPUBuffer(GPUBuffer *buf);
    const std::vector<GPUBuffer*> &GetGPUBufferRegistry() const { return gpu_buffer_registry; }

private: //Buffer相关

    bool            CreateBuffer(DeviceBufferData *buf,BufferUsageFlags buf_usage,VkDeviceSize range,VkDeviceSize size,const void *data,SharingMode sharing_mode,const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());
    bool            CreateBuffer(DeviceBufferData *buf,BufferUsageFlags buf_usage,                   VkDeviceSize size,const void *data,SharingMode sharing_mode,const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current()){return CreateBuffer(buf,buf_usage,size,size,data,sharing_mode,name,loc);}
    bool            CreateBuffer(DeviceBufferData *buf,BufferUsageFlags buf_usage,VkDeviceSize range,VkDeviceSize size,const void *data,SharingMode sharing_mode,MemoryUsage mem_usage,const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());

public: //Buffer相关

    Buffer *  CreateBuffer(BufferUsageFlags buf_usage,VkDeviceSize range,VkDeviceSize size,const void *data,   SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    Buffer *  CreateBuffer(BufferUsageFlags buf_usage,VkDeviceSize range,VkDeviceSize size,                    SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()){return CreateBuffer(buf_usage,range,size,nullptr,sm,loc);}

    Buffer *  CreateBuffer(BufferUsageFlags buf_usage,                   VkDeviceSize size,const void *data,   SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()){return CreateBuffer(buf_usage,size,size,data,sm,loc);}
    Buffer *  CreateBuffer(BufferUsageFlags buf_usage,                   VkDeviceSize size,                    SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()){return CreateBuffer(buf_usage,size,size,nullptr,sm,loc);}

    Buffer *  CreateBuffer(BufferUsageFlags buf_usage,VkDeviceSize range,VkDeviceSize size,const void *data,BufferAllocPolicy policy,SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    Buffer *  CreateBuffer(BufferUsageFlags buf_usage,VkDeviceSize range,VkDeviceSize size,const void *data,BufferAllocPolicy policy,SharingMode sm,BufferUpdateClass update_class, const std::source_location &loc = std::source_location::current());
    Buffer *  CreateBuffer(BufferUsageFlags buf_usage,VkDeviceSize range,VkDeviceSize size,const void *data,SharingMode sm,BufferUpdateClass update_class, const std::source_location &loc = std::source_location::current());
    Buffer *  CreateBuffer(BufferUsageFlags buf_usage,VkDeviceSize range,VkDeviceSize size,BufferAllocPolicy policy,SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()){return CreateBuffer(buf_usage,range,size,nullptr,policy,sm,loc);}

    Buffer *  CreateBuffer(BufferUsageFlags buf_usage,                   VkDeviceSize size,const void *data,BufferAllocPolicy policy,SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()){return CreateBuffer(buf_usage,size,size,data,policy,sm,loc);}
    Buffer *  CreateBuffer(BufferUsageFlags buf_usage,                   VkDeviceSize size,BufferAllocPolicy policy,SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()){return CreateBuffer(buf_usage,size,size,nullptr,policy,sm,loc);}

    Buffer *  CreateBuffer(const ObjectNameBuilder &name,
                                 BufferUsageFlags buf_usage,
                                 VkDeviceSize range,
                                 VkDeviceSize size,
                                 const void *data,
                                 BufferAllocPolicy policy,
                                 SharingMode sm = SharingMode::Exclusive,
                                 BufferUpdateClass update_class = BufferUpdateClass::Default,
                                 const std::source_location &loc = std::source_location::current());

    StagedBuffer *  CreateStagedBuffer(const ObjectNameBuilder &name, BufferUsageFlags usage, VkDeviceSize size, const void *data = nullptr, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());
    StagedBuffer *  CreateStagedBuffer(BufferUsageFlags usage, VkDeviceSize size, const void *data = nullptr, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());

    VertexAttribBuffer *           CreateVertexAttribBuffer   (VkFormat format, uint32_t count,const void *data,BufferAllocPolicy policy,SharingMode sm=SharingMode::Exclusive,BufferUpdateClass update_class=BufferUpdateClass::Default, const std::source_location &loc = std::source_location::current());
    VertexAttribBuffer *           CreateVertexAttribBuffer   (const ObjectNameBuilder &name, VkFormat format, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sm=SharingMode::Exclusive, BufferUpdateClass update_class=BufferUpdateClass::Default, const std::source_location &loc = std::source_location::current());
    VertexAttribBuffer *           CreateVertexAttribBuffer   (VkFormat format, uint32_t count,const void *data,    SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()){return CreateVertexAttribBuffer(format,count,data,BufferAllocPolicy::Auto,sm,BufferUpdateClass::Default,loc);}
    VertexAttribBuffer *           CreateVertexAttribBuffer   (VkFormat format, uint32_t count,                     SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current()){return CreateVertexAttribBuffer(format,count,nullptr,BufferAllocPolicy::Auto,sm,BufferUpdateClass::Default,loc);}

    const bool      IsSupport       (const IndexType &type)const; ///<检测是否支持某种索引类型
    const IndexType ChooseIndexType (const VkDeviceSize &vertex_count)const;                    ///<求一个合适的索引类型
    const bool      CheckIndexType  (const IndexType,const VkDeviceSize &vertex_count)const;    ///<检测一个索引类型是否合适

    IndexBuffer *   CreateIndexBuffer   (const ObjectNameBuilder &name, IndexType type, uint32_t count, const void *data, BufferAllocPolicy policy, SharingMode sm=SharingMode::Exclusive, BufferUpdateClass update_class=BufferUpdateClass::Default, const std::source_location &loc = std::source_location::current());
    IndexBuffer *   CreateIndexBuffer   (IndexType type,  uint32_t count,const void *  data,BufferAllocPolicy policy,SharingMode sm=SharingMode::Exclusive,BufferUpdateClass update_class=BufferUpdateClass::Default, const std::source_location &loc = std::source_location::current());
    IndexBuffer *   CreateIndexBuffer   (IndexType type,  uint32_t count,const void *  data,  SharingMode sm=SharingMode::Exclusive, BufferUpdateClass update_class=BufferUpdateClass::Default, const std::source_location &loc = std::source_location::current()){return CreateIndexBuffer(type,count,data,BufferAllocPolicy::Auto,sm,update_class,loc);}

    IndexBuffer *   CreateIndexBuffer   (IndexType type,  uint32_t count,                     SharingMode sm=SharingMode::Exclusive, BufferUpdateClass update_class=BufferUpdateClass::Default, const std::source_location &loc = std::source_location::current()){return CreateIndexBuffer(type,           count,nullptr,sm,update_class,loc);}

    const VkDeviceSize GetUBOAlign();
    const VkDeviceSize GetSSBOAlign();
    const VkDeviceSize GetUBORange();
    const VkDeviceSize GetSSBORange();

    VkDeviceSize AlignStructuredBufferSize(VkDeviceSize size,BufferUsageFlags usage) const
    {
        if(!usage.HasAny(BufferUsageFlagBits::eUniformBuffer | BufferUsageFlagBits::eStorageBuffer))
            return size;

        const VkDeviceSize atom_size = attr->physical_device->GetLimits().nonCoherentAtomSize;
        if(atom_size == 0)
            return size;

        return hgl_align(size, atom_size);
    }

    template<typename T>
    static void LogCreateBufferBegin(const char *name,const ShaderBufferDesc *desc,BufferUpdateClass update_class)
    {
#ifdef _DEBUG
        MLogWarningF(ECSCore,"[Create{}] type={} size={} desc={:p} update_class={}",
                    name,
                    typeid(T).name(),
                    static_cast<unsigned long long>(T::GetSize()),
                    (void *)desc,
                    static_cast<unsigned>(update_class));
#endif//_DEBUG
    }

    template<typename T>
    static void LogCreateBufferEnd(const char *name,Buffer *buf)
    {
#ifdef _DEBUG
        MLogWarningF(ECSCore,"[Create{}] type={} buffer={:p} mem={:p} memSize={} bufRange={}",
                    name,
                    typeid(T).name(),
                    (void *)buf,
                    buf ? (void *)static_cast<VkDeviceMemory>(buf->GetVkMemory()) : nullptr,
                    buf && buf->GetMemory() ? static_cast<unsigned long long>(buf->GetMemory()->GetSize()) : 0ULL,
                    buf ? static_cast<unsigned long long>(buf->GetSize()) : 0ULL);
#endif//_DEBUG
    }

    template<typename T,typename... Args>
    static std::enable_if_t<std::is_constructible<T, Args..., VkDeviceSize>::value, T *>
    CreateBufferObjectWithAligned(VkDeviceSize aligned_size, Args&&... args)
    {
        return new T(std::forward<Args>(args)..., aligned_size);
    }

    template<typename T,typename... Args>
    static std::enable_if_t<!std::is_constructible<T, Args..., VkDeviceSize>::value, T *>
    CreateBufferObjectWithAligned(VkDeviceSize, Args&&... args)
    {
        return new T(std::forward<Args>(args)...);
    }

#define CREATE_BUFFER_OBJECT(LargeName,type,bda)    Buffer *Create##LargeName(                   VkDeviceSize size,void *data,BufferAllocPolicy policy,SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())  {return CreateBuffer((VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)),size ,size,data,      policy,sm,loc);} \
                                                Buffer *Create##LargeName(                   VkDeviceSize size,             SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())  {return CreateBuffer((VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)),size ,size,nullptr,   BufferAllocPolicy::Auto,sm,loc);} \
                                                Buffer *Create##LargeName(                   VkDeviceSize size,void *data,  SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())  {return CreateBuffer((VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)),size ,size,data,      BufferAllocPolicy::Auto,sm,loc);} \
                                                Buffer *Create##LargeName(VkDeviceSize range,VkDeviceSize size,void *data,BufferAllocPolicy policy,SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())  {return CreateBuffer((VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)),range,size,data,      policy,sm,loc);} \
                                                Buffer *Create##LargeName(VkDeviceSize range,VkDeviceSize size,             SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())  {return CreateBuffer((VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)),range,size,nullptr,   BufferAllocPolicy::Auto,sm,loc);} \
                                                Buffer *Create##LargeName(VkDeviceSize range,VkDeviceSize size,void *data,  SharingMode sm=SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())  {return CreateBuffer((VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)),range,size,data,      BufferAllocPolicy::Auto,sm,loc);} \
\
    Buffer *Create##LargeName(                   VkDeviceSize size,void *data,BufferAllocPolicy policy,SharingMode sm,BufferUpdateClass update_class, const std::source_location &loc = std::source_location::current())  {return CreateBuffer((VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)),size ,size,data,      policy,sm,update_class,loc);} \
    Buffer *Create##LargeName(VkDeviceSize range,VkDeviceSize size,void *data,BufferAllocPolicy policy,SharingMode sm,BufferUpdateClass update_class, const std::source_location &loc = std::source_location::current())  {return CreateBuffer((VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)),range,size,data,      policy,sm,update_class,loc);} \
\
    template<typename T> T *Create##LargeName(const DescriptorSetType &set_type,const AnsiString &name, const std::source_location &loc = std::source_location::current())  \
    {   \
        const VkDeviceSize range_size = T::GetSize();    \
        const VkDeviceSize alloc_size = AlignStructuredBufferSize(range_size, (VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)));    \
        Buffer *buf=Create##LargeName(range_size, alloc_size, nullptr, BufferAllocPolicy::Auto, SharingMode::Exclusive, BufferUpdateClass::Default, loc);    \
        return(buf?CreateBufferObjectWithAligned<T>(alloc_size, buf, set_type, name, true):nullptr);  \
    }   \
\
    template<typename T> T *Create##LargeName(const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current())  \
    {   \
        const VkDeviceSize range_size = T::GetSize();    \
        const VkDeviceSize alloc_size = AlignStructuredBufferSize(range_size, (VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)));    \
        Buffer *buf=CreateBuffer(name, (VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)), range_size, alloc_size, nullptr, BufferAllocPolicy::Auto, SharingMode::Exclusive, BufferUpdateClass::Default, loc);    \
        return(buf?CreateBufferObjectWithAligned<T>(alloc_size, buf, true):nullptr);  \
    }   \
\
    template<typename T> T *Create##LargeName(const ObjectNameBuilder &name, const ShaderBufferDesc *desc, const std::source_location &loc = std::source_location::current())  \
    {   \
        const VkDeviceSize range_size = T::GetSize();    \
        const VkDeviceSize alloc_size = AlignStructuredBufferSize(range_size, (VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)));    \
        Buffer *buf=CreateBuffer(name, (VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)), range_size, alloc_size, nullptr, BufferAllocPolicy::Auto, SharingMode::Exclusive, BufferUpdateClass::Default, loc);    \
        return(buf?CreateBufferObjectWithAligned<T>(alloc_size, buf, desc, true):nullptr);  \
    }   \
\
    template<typename T> T *Create##LargeName(const ObjectNameBuilder &name, const ShaderBufferDesc *desc, BufferUpdateClass update_class, const std::source_location &loc = std::source_location::current())  \
    {   \
        const VkDeviceSize range_size = T::GetSize();    \
        const VkDeviceSize alloc_size = AlignStructuredBufferSize(range_size, (VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)));    \
        Buffer *buf=CreateBuffer(name, (VK_BUFFER_USAGE_##type##_BUFFER_BIT|(bda)), range_size, alloc_size, nullptr, BufferAllocPolicy::Auto, SharingMode::Exclusive, update_class, loc);    \
        return(buf?CreateBufferObjectWithAligned<T>(alloc_size, buf, desc, true):nullptr);  \
    }

    CREATE_BUFFER_OBJECT(UBO,UNIFORM,0)
    CREATE_BUFFER_OBJECT(SSBO,STORAGE,VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
    CREATE_BUFFER_OBJECT(INBO,INDIRECT,0)

#undef CREATE_BUFFER_OBJECT

    Buffer *CreateUBO(const AnsiString &name, VkDeviceSize size, void *data, BufferAllocPolicy policy, SharingMode sm, BufferUpdateClass update_class, const std::source_location &loc = std::source_location::current())
    {
        Buffer *buf = CreateUBO(size, data, policy, sm, update_class);
        return AdmitBufferPayload(buf, name, loc);
    }

    Buffer *CreateUBO(const AnsiString &name, VkDeviceSize size, void *data, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())
    {
        return CreateUBO(name, size, data, BufferAllocPolicy::Auto, sm, BufferUpdateClass::Default, loc);
    }

    Buffer *CreateUBO(const AnsiString &name, VkDeviceSize size, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())
    {
        return CreateUBO(name, size, nullptr, BufferAllocPolicy::Auto, sm, BufferUpdateClass::Default, loc);
    }

    Buffer *CreateSSBO(const AnsiString &name, VkDeviceSize size, void *data, BufferAllocPolicy policy, SharingMode sm, BufferUpdateClass update_class, const std::source_location &loc = std::source_location::current())
    {
        Buffer *buf = CreateSSBO(size, data, policy, sm, update_class);
        return AdmitBufferPayload(buf, name, loc);
    }

    Buffer *CreateSSBO(const AnsiString &name, VkDeviceSize size, void *data, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())
    {
        return CreateSSBO(name, size, data, BufferAllocPolicy::Auto, sm, BufferUpdateClass::Default, loc);
    }

    Buffer *CreateSSBO(const AnsiString &name, VkDeviceSize size, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())
    {
        return CreateSSBO(name, size, nullptr, BufferAllocPolicy::Auto, sm, BufferUpdateClass::Default, loc);
    }

    // 材质数据 Arena 专用：STORAGE|SHADER_DEVICE_ADDRESS usage，
    // 内存以 VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT 分配，强制 CPU 可见（HOST_VISIBLE|HOST_COHERENT，
    // ReBAR 设备优先 DEVICE_LOCAL），可整块持久映射。不可 realloc（地址稳定性红线）。
    Buffer *CreateArenaBuffer(const AnsiString &name, VkDeviceSize size, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current());

    // 查询 buffer 的设备地址（vkGetBufferDeviceAddress）。要求 buffer 以
    // SHADER_DEVICE_ADDRESS usage 创建、其内存以 DEVICE_ADDRESS flag 分配。
    uint64_t GetBufferDeviceAddress(VkBuffer buf) const;

    // 16B 对齐校验版：地址非 16 对齐时记错误日志并返回 0。
    // BDA 编码规范：buffer_reference_align=16 的承诺必须由基址兑现。
    uint64_t GetBufferDeviceAddressAligned16(VkBuffer buf) const;

    Buffer *CreateINBO(const AnsiString &name, VkDeviceSize size, void *data, BufferAllocPolicy policy, SharingMode sm, BufferUpdateClass update_class, const std::source_location &loc = std::source_location::current())
    {
        Buffer *buf = CreateINBO(size, data, policy, sm, update_class);
        return AdmitBufferPayload(buf, name, loc);
    }

    Buffer *CreateINBO(const AnsiString &name, VkDeviceSize size, void *data, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())
    {
        return CreateINBO(name, size, data, BufferAllocPolicy::Auto, sm, BufferUpdateClass::Default, loc);
    }

    Buffer *CreateINBO(const AnsiString &name, VkDeviceSize size, SharingMode sm = SharingMode::Exclusive, const std::source_location &loc = std::source_location::current())
    {
        return CreateINBO(name, size, nullptr, BufferAllocPolicy::Auto, sm, BufferUpdateClass::Default, loc);
    }

    // 间接绘制计数缓冲（INDIRECT|STORAGE|TRANSFER_DST|SHADER_DEVICE_ADDRESS，支持 Compute Shader 写入
    // 与 DrawMeshTasksIndirectCount 读取）。带 BDA usage：compute 侧地址经 push constant 下发后
    // 用 buffer_reference 直接写计数值（无描述符集）。
    Buffer *CreateDrawCountBuffer(const AnsiString &name, uint32_t count = 1, BufferAllocPolicy policy = BufferAllocPolicy::Auto, const std::source_location &loc = std::source_location::current())
    {
        const VkDeviceSize bytes = sizeof(uint32_t) * (count > 0 ? count : 1);
        Buffer *buf = CreateBuffer(name,
                                         VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                         bytes, bytes, nullptr, policy, SharingMode::Exclusive, BufferUpdateClass::Default, loc);
        return buf;
    }

public: //间接绘制

    bool CreateIndirectCommandBuffer(DeviceBufferData *,const uint32_t cmd_count,const uint32_t cmd_size,const ObjectNameBuilder &name,SharingMode sm=SharingMode::Exclusive);
    bool CreateIndirectCommandBuffer(DeviceBufferData *,const uint32_t cmd_count,const uint32_t cmd_size,BufferAllocPolicy policy,GPUBuffer **staged_out,const ObjectNameBuilder &name,BufferUsageFlags extra_usage=BufferUsageFlags{},SharingMode sm=SharingMode::Exclusive);

    // 间接绘制缓冲创建（必须传入名字用于追踪）
    IndirectDispatchBuffer *    CreateIndirectDispatchBuffer(   const uint32_t cmd_count,const ObjectNameBuilder &name,SharingMode sm=SharingMode::Exclusive);
    IndirectDispatchBuffer *    CreateIndirectDispatchBuffer(   const uint32_t cmd_count,BufferAllocPolicy policy,const ObjectNameBuilder &name,SharingMode sm=SharingMode::Exclusive);
    IndirectMeshTaskBuffer *    CreateIndirectMeshTaskBuffer(   const uint32_t cmd_count,const ObjectNameBuilder &name,SharingMode sm=SharingMode::Exclusive);
    IndirectMeshTaskBuffer *    CreateIndirectMeshTaskBuffer(   const uint32_t cmd_count,BufferAllocPolicy policy,const ObjectNameBuilder &name,BufferUsageFlags extra_usage=BufferUsageFlags{},SharingMode sm=SharingMode::Exclusive);

public: //

    Sampler *CreateSampler(VkSamplerCreateInfo *sci=nullptr);

public: //shader & material

    ShaderModule *CreateShaderModule(VkShaderStageFlagBits,const uint32_t *,const size_t);

    VkPipelineLayout CreateGlobalPipelineLayout(VkDescriptorSetLayout bindless_layout = VK_NULL_HANDLE,
                                                const VkPushConstantRange *push_constants = nullptr,
                                                uint32_t push_constant_count = 0);

public: //Command Buffer 相关

    VkCommandBuffer  CreateCommandBuffer(VkCommandPool pool, const AnsiString &name);
    VkCommandBuffer  CreateCommandBuffer(const AnsiString &name);

    RenderCmdBuffer * CreateRenderCommandBuffer(const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());
    TextureCmdBuffer *CreateTextureCommandBuffer(const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());
    TextureCmdBuffer *CreateTransferTextureCommandBuffer(const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());
    ComputeCmdBuffer *CreateComputeCommandBuffer(const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());

public:

    Fence *      CreateFence(const ObjectNameBuilder &name, bool create_signaled = false, const std::source_location &loc = std::source_location::current());
    Fence *      CreateFence(bool create_signaled, const std::source_location &loc = std::source_location::current());
    Semaphore *  CreateGPUSemaphore(const ObjectNameBuilder &name, const std::source_location &loc = std::source_location::current());

    /// 创建 timeline 信号量（A1/A7 的跨车道排序原语）。
    /// 初始值一般取 0；此后每次提交前用 Semaphore::PeekNextValue() 预览信号值（不推进状态），
    /// 仅在该次 queue submit 成功后用 Semaphore::CommitSignalValue() 落地。
    Semaphore *  CreateTimelineSemaphore(const ObjectNameBuilder &name, const uint64_t initial_value = 0, const std::source_location &loc = std::source_location::current());

    Queue *CreateQueue(const ObjectNameBuilder &name, const uint32_t fence_count=1, const bool create_signaled=false, const std::source_location &loc = std::source_location::current());
    Queue *CreateTransferQueue(const ObjectNameBuilder &name, const uint32_t fence_count=1, const bool create_signaled=false, const std::source_location &loc = std::source_location::current());

    /// 帧外读回（buffer/texture/批量）共用的持久托管提交 wrapper。
    ///
    /// 懒创建并缓存在设备内；绑定图形物理队列，fence 环容量覆盖批量退休队列上限
    /// （环满时 `Submit` 内部有界等待旧槽，绝不无界阻塞创建路径）。
    /// 返回的 wrapper 所有权属于设备：调用方不得删除，也不得缓存跨设备关闭使用。
    /// 设备未注册 tracker 或创建失败时返回 nullptr（fail closed，调用方须按失败处理）。
    Queue *GetReadbackQueue(const std::source_location &loc = std::source_location::current());

    /// L3-1a：取得本设备的读回退休账本（懒创建，所有权属设备）。
    /// 读回入口必须用本设备的账本做容量预留；nullptr ⇒ 调用方 fail closed。
    ReadbackRetirementBook *GetReadbackRetirementBook();

    /// 本设备当前挂账数量（**不创建**账本，供诊断/测试与关闭报告使用）。
    uint32_t GetReadbackRetirementCount();

    /// 遍历**所有在世设备**，各自收割本设备账本；返回释放条目总数。
    /// 供帧边界的无设备调用点（`RetirePendingReadbacks()`）使用：不维护进程级静态数组。
    static uint32_t HarvestAllReadbackRetirements();

    /// 遍历所有在世设备汇总挂账数量（诊断用）。
    static uint32_t CountAllReadbackRetirements();

public: // Compute Pipeline相关

    /**
     * 创建计算管线
     * @param name 管线名称
     * @param shader_module 计算着色器模块
     * @param pipeline_layout 管线布局
     * @param owns_pipeline_layout true 时 ComputePipeline 析构时一并销毁 layout
     *                             （专用 layout）；false 时不拥有（共享全局 layout）
     * @return 计算管线指针，失败返回nullptr
     */
    ComputePipeline *CreateComputePipeline(const AnsiString &name, VkShaderModule shader_module, VkPipelineLayout pipeline_layout, const bool owns_pipeline_layout=false);

};//class Device
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
