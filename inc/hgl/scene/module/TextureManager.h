#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/scene/module/GraphModule.h>
#include<hgl/core/ResourceHolderRights.h>
#include<hgl/scene/core/CredentialRetireBook.h>
#include<hgl/type/OrderedSet.h>
#include<hgl/type/BidirectionalMap.h>
#include<hgl/type/IDName.h>
#include<hgl/type/RectScope.h>
#include<hgl/scene/data/ImageRegion.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/scene/vulkan/assets/TextureAsset.h>
#include<hgl/scene/module/GpuUploadTask.h>
#include<hgl/scene/module/GpuUploadQueue.h>
#include<hgl/scene/module/TextureCandidateUpload.h>
#include<hgl/scene/module/ProgramTextureArray.h>
#include<hgl/render/vulkan/UploadLaneProvider.h>
#include<hgl/render/vulkan/TextureRetireClock.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/scene/module/TextureAssetTable.h>
#include<hgl/type/ValueArray.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl { class LoadedFileManager; }
namespace hgl::ecs{ class TextureStreamingSystem; }//namespace hgl::ecs

namespace hgl::scene{

// 公开签名里的 RectScope2ui 来自 CMMath；不要再依赖 ViewportInfo.h 的
// `using namespace hgl::math` 传递可见性（契约层移走后该路径不再成立）。
using namespace hgl::math;

class RenderTargetManager;
class TextureMipStreamer;

GRAPH_MODULE_CLASS(TextureManager), public ::hgl::render::vulkan::TextureOwner, public ::hgl::render::vulkan::UploadLaneProvider
{
    ::hgl::render::vulkan::Queue *texture_queue=nullptr;
    ::hgl::render::vulkan::TextureCmdBuffer *texture_cmd_buf=nullptr;
    GpuUploadQueue *upload_queue=nullptr;
    TextureMipStreamer *mip_streamer=nullptr;

    /// R1-a：上传队列关闭被"静默未证明"挡住（资源按残留保留，可重试）。
    bool upload_close_blocked=false;

private:

    /// 候选整图上传事务（sc-texsync）：按逻辑目标串行化、独立候选图与 staging。
    ValueArray<TextureCandidateUpload *> candidate_uploads_;
    uint64 next_candidate_upload_id_ = 1;
    VkDeviceSize candidate_upload_budget_bytes_ = ~0ull;
    VkDeviceSize candidate_upload_used_bytes_ = 0;

    /// CPU-authoritative program texture arrays (sc-tex): full canonical snapshot
    /// per managed array plus its pending copy-on-write candidate.
    struct ProgramTextureArrayState;
    ValueArray<ProgramTextureArrayState *> program_texture_arrays_;
    uint64_t program_texture_authority_bytes_ = 0;
    ProgramTextureArrayState *FindProgramTextureArray(const ::hgl::render::vulkan::Texture2DArray *target) const;
    void ReleaseProgramTextureArrayState(ProgramTextureArrayState *state);
    void ClearProgramTexturePendingUpload(uint64_t upload_id);
    bool CommitProgramTextureArrayPublish(::hgl::render::vulkan::Texture2DArray *target,
                                          ::hgl::render::vulkan::Texture2DArray *candidate,
                                          uint64_t upload_id,
                                          uint64_t next_content_revision);
    static bool OnProgramTextureArrayPublish(void *user,
                                             ::hgl::render::vulkan::Texture2DArray *target,
                                             ::hgl::render::vulkan::Texture2DArray *candidate,
                                             uint64_t next_content_revision,
                                             const char *reason);

    TextureCandidateUpload *FindCandidateUpload(uint64 id) const;
    TextureCandidateUpload *FindActiveCandidateUpload(const ::hgl::render::vulkan::Texture2DArray *target) const;
    bool CreateCandidateTexture2DArrayForUpdate(const TextureCandidateImageSpec &spec,
                                                VkImageAspectFlags aspect,
                                                ::hgl::render::vulkan::Texture2DArray *&out_texture,
                                                const char *&out_reason);
    void DestroyCandidateTexture(::hgl::render::vulkan::Texture2DArray *candidate);
    void ReleaseCandidateUploadData(TextureCandidateUpload &upload,bool release_image,const char *reason);
    void ReleaseAllCandidateUploads(const char *reason);
    TextureCandidatePublishOutcome TryPublishCandidateUpload(TextureCandidateUpload &upload,const char **out_reason);

private:

    struct TextureArrayOperation;

    /// 普通 Texture2DArray 加载的唯一操作状态：规约、共享本体、逐层
    /// IO/GPU 任务、终止与发布均归管理侧；ECS 只转发路由和驱动读取。
    ValueArray<TextureArrayOperation *> array_operations_;
    uint64 next_array_operation_id_ = 1;

    TextureArrayOperation *FindArrayOperation(uint64 operation_id) const;
    TextureArrayOperation *FindActiveArrayOperation(const TextureHandle &handle) const;
    void SyncArrayAssetLayerStates(TextureArrayOperation &op);
    void FailArrayOperation(TextureArrayOperation &op, const char *reason);
    void SettleArrayFinalize(TextureArrayOperation &op);
    void DestroyArrayOperation(TextureArrayOperation *op);
    static void OnArrayUploadTask(GpuUploadTask *task, void *user_data);

private:

    ::hgl::render::vulkan::TextureID texture_serial=0;

    const ::hgl::render::vulkan::TextureID AcquireID(){return texture_serial++;}                       ///<取得一个新的纹理ID

private:

    OrderedSet<VkImage> image_set;
    OrderedSet<::hgl::render::vulkan::Texture *> texture_set;                                           ///<纹理合集

    BidirectionalMap<::hgl::render::vulkan::TextureID,::hgl::render::vulkan::Texture *> texture_by_id;          ///< ID <-> Texture* 双向映射
    BidirectionalMap<OSString,::hgl::render::vulkan::Texture *> texture_by_filename[2];       ///< 2D，按 auto_mipmaps 分别缓存
    BidirectionalMap<OSString,::hgl::render::vulkan::Texture *> texture_cube_by_filename[2];  ///< Cube，按 auto_mipmaps 分别缓存

    /// 纹理句柄表（**资产查找与 RenderTarget 绑定**域；不含纹理创建/上传）。
    /// 按文件名 / 数组 URI / (target,attachment) 三种口径去重，明细见该类。
    TextureAssetTable texture_asset_table{this};

    /// RT 附件重绑（创建/重建/销毁）的单调修订号：材质侧据此重取 bindless 句柄。
    uint64_t render_target_binding_revision = 0;

    /**
     * 设备属性的寿命令牌：用途证据门用它取得索引。
     *
     * 与 `BufferManager` 同因：模块由 `GraphModuleManager` 以 `nullptr` 上下文构造、
     * 之后才 `SetGraphicsContext`，构造期取不到设备 ⇒ 真正取得点在
     * `OnGraphicsContextChanged`。
     */
    ::hgl::render::vulkan::DeviceRuntimeLease dev_attr_lifetime;

    static ::hgl::render::vulkan::ResourceUseIndexAccess UseIndexProviderThunk(void *user) noexcept;

    /**
     * 纹理**本体（图像分配）**身份槽表。
     *
     * 与 `texture_asset_table` 是两个不同粒度的权威：
     *   - 资产句柄：材质引用了哪份资产，可跨附件重建保留；
     *   - 本体句柄（本表）：这块图像分配是谁，随重建换代。
     * Vulkan 用途账本只认本体句柄（见 `MakeAttachmentResourceIdentity`）。
     */
    using TextureObjectSlotMap = GenerationalSlotMap<TextureObjectTag, ::hgl::render::vulkan::Texture>;

    TextureObjectSlotMap texture_object_slots;

    /**
     * 图像**视图**身份槽表（c21-images）。
     *
     * 与上面两个粒度都不同：资产句柄回答「材质引用了哪份资产」，本体句柄回答
     * 「这块图像分配是谁」，视图句柄回答「这张 `VkImageView` 是谁」。一块图像
     * 可以有多张视图（附件/采样/bindless 伴生），共享 `VkImage` 但各自持有独立
     * GPU 资源 ⇒ 必须能各自退休；图像本体则等到该纹理的视图借用清零后才销毁。
     */
    ::hgl::render::vulkan::ImageViewSlotMap image_view_slots;

    /// 在 `Texture` 构造/伴生视图创建时登记视图身份并回填。
    ImageViewHandle RegisterImageView(::hgl::render::vulkan::ImageView *view) override;

    /// 释放视图身份：无借用当场销毁，借用中推迟（`~Texture` 与关闭路径共用）。
    bool ReleaseImageView(::hgl::render::vulkan::ImageView *view) override;

    /// 该纹理的两张视图是否还有借用在手（`Release` 门禁与帧边界回收用）。
    uint32 BorrowedViewCountOf(const ::hgl::render::vulkan::Texture *tex) const;

    /// 在 `Add` 时为纹理登记本体身份并回填（一次性）。失败 ⇒ 无效句柄，账本 fail-closed。
    TextureObjectHandle RegisterTextureIdentity(::hgl::render::vulkan::Texture *tex);

    /// 物理销毁纹理前释放本体槽位；未登记或无槽位时无操作。
    void ReleaseTextureIdentity(::hgl::render::vulkan::Texture *tex);

    /// 凭据退休请求簿（**非拥有**，归 `GraphicsContext` 的值成员）。为空 ⇒ `Destory`
    /// 只处理纹理本体，壳体仍等 `ReleaseAll()`（接线前行为）。
    CredentialRetireBook *credential_retire_book=nullptr;

    /// 取得（一次）设备属性寿命令牌并注入用途证据门。
    void AcquireDeviceAttrLifetime();

    /**
     * 纹理资产份额注册表（**非拥有**，归 `GraphicsContext` 的值成员）。
     *
     * 为空 ⇒ 份额机制未接线：`AcquireTextureShare` 一律失败、`HasTextureShares`
     * 恒 false，行为与接线前逐字一致（同 `dev_attr_lifetime` 的处理方式）。
     */
    ResourceHolderRegistry<TextureAssetTag> *texture_holders=nullptr;

    /// 最后一份份额归还时的同步交接：把该句柄泊入凭据退休请求簿。
    /// 只**受理**退休请求、不在此处泵动（泵动会重入执行器）。
    static bool TextureLastShareReturnThunk(void *user,TextureHandle handle);

private:

    struct PendingTextureDelete
    {
        ::hgl::render::vulkan::Texture *texture=nullptr;

        /// 最早可真正 delete 的「已成功提交」计数（R3-G）。UINT64_MAX = 无凭据，永久 pin。
        uint64_t ready_epoch=UINT64_MAX;
    };
    ValueArray<PendingTextureDelete> pending_texture_deletes_;

    /// T-3：关闭期「静默未证明」被拒的销毁次数（关闭报告/验收可见）。
    uint32 shutdown_texture_refusals_ = 0;

    /// 退休时钟来源：主图形队列（由 ecs 侧每帧幂等绑定，见 SetRetireClockQueue）。
    /// 未绑定 ⇒ 提交计数与水位都按 0 处理 ⇒ 运行期一个都不回收，只在关闭静默点清。
    ::hgl::render::vulkan::Queue *retire_clock_queue=nullptr;

    const ::hgl::render::vulkan::TextureID Add(::hgl::render::vulkan::Texture *);
    const ::hgl::render::vulkan::TextureID Add(::hgl::render::vulkan::Texture *,const OSString &,bool auto_mipmaps);

    /**
     * R2-C 关闭闸门的两个内部探针（都转接给所属 `GraphicsContext` 的闸门）。
     *
     * - 无上下文（离线工具 / 单元自建）⇒ 恒 `true`，独立使用行为不变；
     * - 拒绝时由上下文的闸门统一计数并打一条日志，报告里 `refused_admissions`
     *   与 `refused_retirements` 一处可查。
     */
    bool AdmissionsAllowed(const char *what);
    bool RetireAllowed(const char *what);

    /// 退休时钟读数（R3-G）：未绑定时钟一律返回 0，调用方据此退回「不造凭据 / 不回收」。
    uint64_t GetRetireSubmitSerial()const;
    uint64_t GetProvenCompletedEpoch()const;

public:

    TextureManager(GraphicsContext *gc);
    virtual ~TextureManager();

    // ── TextureOwner（下层契约；见 inc/hgl/render/vulkan/VKTextureOwner.h）──

    /// 设备句柄（与模块基类同名成员并存会歧义 ⇒ 契约用独立名字）
    VkDevice GetOwnerVkDevice() const override { return GetVkDevice(); }

    /// 纹理析构前：通知 bindless 经理 + 从本管理器的三张登记表注销
    void OnTextureDestroying(::hgl::render::vulkan::Texture *texture) override;

    /// 上传车道信号（下层契约；交换链提交期用它串起所有在飞 DMA 拷贝）
    ::hgl::render::vulkan::UploadLaneSignal GetUploadLaneSignal() const override;

    const VkFormatProperties GetFormatProperties(const VkFormat)const;

public:     //Buffer

    ::hgl::render::vulkan::Buffer *CreateTransferSourceBuffer(const VkDeviceSize,const void *data_ptr=nullptr,
                                             const std::source_location &loc=std::source_location::current());

protected:

    void OnGraphicsContextChanged(GraphicsContext *gc) override;

private:

    void EnsureTransferResources();

private:     //Image

    VkImage CreateImage         (VkImageCreateInfo *);
    void    DestroyImage        (VkImage);

private:    //texture

    bool CopyBufferToImage      (const CopyBufferToImageInfo *info,VkPipelineStageFlags2 destinationStage);

    bool CopyBufferToImage      (::hgl::render::vulkan::Texture *,VkBuffer buf,const VkBufferImageCopy *,const int count,const uint32_t base_layer,const uint32_t layer_count,VkPipelineStageFlags2);//=VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);

    bool CopyBufferToImage2D    (::hgl::render::vulkan::Texture *tex,VkBuffer buf,const VkBufferImageCopy *bic_list,const int bic_count,  VkPipelineStageFlags2 dstStage){return CopyBufferToImage(tex,buf,bic_list,   bic_count,  0,1,dstStage);}
    bool CopyBufferToImage2D    (::hgl::render::vulkan::Texture *tex,VkBuffer buf,const VkBufferImageCopy *bic,                           VkPipelineStageFlags2 dstStage){return CopyBufferToImage(tex,buf,bic,        1,          0,1,dstStage);}

    bool CopyBufferToImageCube  (::hgl::render::vulkan::Texture *tex,VkBuffer buf,const VkBufferImageCopy *bic_list,const int bic_count,  VkPipelineStageFlags2 dstStage){return CopyBufferToImage(tex,buf,bic_list,   bic_count,  0,6,dstStage);}
    bool CopyBufferToImageCube  (::hgl::render::vulkan::Texture *tex,VkBuffer buf,const VkBufferImageCopy *bic,                           VkPipelineStageFlags2 dstStage){return CopyBufferToImage(tex,buf,bic,        1,          0,6,dstStage);}

    bool CommitTexture2D        (::hgl::render::vulkan::Texture2D *,VkBuffer buf,VkPipelineStageFlags2 stage);
    bool CommitTexture2DMipmaps (::hgl::render::vulkan::Texture2D *,VkBuffer buf,const VkExtent3D &,uint32_t);

    bool CommitTextureCube          (::hgl::render::vulkan::TextureCube *,VkBuffer buf,const uint32_t mipmaps_zero_bytes,VkPipelineStageFlags2 stage);
    bool CommitTextureCubeMipmaps   (::hgl::render::vulkan::TextureCube *,VkBuffer buf,const VkExtent3D &,uint32_t);

    bool SubmitTexture          (::hgl::render::vulkan::TextureCmdBuffer *cmd_buf);                                        ///<提交纹理处理到队列

public: //Format

    bool CheckFormatSupport(const VkFormat,const uint32_t bits,::hgl::render::vulkan::ImageTiling tiling=::hgl::render::vulkan::ImageTiling::Optimal)const;

    bool CheckTextureFormatSupport(const VkFormat fmt,::hgl::render::vulkan::ImageTiling tiling=::hgl::render::vulkan::ImageTiling::Optimal)const{return CheckFormatSupport(fmt,VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,tiling);}

    bool CheckColorAttachmentFormatSupport(const VkFormat fmt)const{return CheckFormatSupport(fmt,VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT,::hgl::render::vulkan::ImageTiling::Optimal);}
    bool CheckDepthStencilAttachFormatSupport(const VkFormat fmt)const{return CheckFormatSupport(fmt,VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT,::hgl::render::vulkan::ImageTiling::Optimal);}

public: //Create/Chagne

    /// 等待纹理队列上已提交的命令全部完成；用于采样前确认写入已对 GPU 可见。
    bool WaitTextureQueue();

    ::hgl::render::vulkan::Texture2D *CreateTexture2D(::hgl::render::vulkan::TextureData *);
    ::hgl::render::vulkan::Texture2D *CreateTexture2D(::hgl::render::vulkan::TextureCreateInfo *ci);

    ::hgl::render::vulkan::Texture2DArray *CreateTexture2DArray(::hgl::render::vulkan::TextureData *);
    ::hgl::render::vulkan::Texture2DArray *CreateTexture2DArray(::hgl::render::vulkan::TextureCreateInfo *ci);
    ::hgl::render::vulkan::Texture2DArray *CreateTexture2DArray(const uint32_t w,const uint32_t h,const uint32 l,const VkFormat fmt,const uint32_t mip_levels=1);

    ::hgl::render::vulkan::TextureCube *CreateTextureCube(::hgl::render::vulkan::TextureData *);
    ::hgl::render::vulkan::TextureCube *CreateTextureCube(::hgl::render::vulkan::TextureCreateInfo *ci);

    bool ChangeTexture2D(::hgl::render::vulkan::Texture2D *,::hgl::render::vulkan::Buffer *buf,                         const ValueArray<Image2DRegion> &,   VkPipelineStageFlags2=VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
    bool ChangeTexture2D(::hgl::render::vulkan::Texture2D *,::hgl::render::vulkan::Buffer *buf,                         const RectScope2ui &,               VkPipelineStageFlags2=VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
    bool ChangeTexture2D(::hgl::render::vulkan::Texture2D *,const void *data,const VkDeviceSize size,  const RectScope2ui &,               VkPipelineStageFlags2=VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);

    bool ChangeTexture2DArray(::hgl::render::vulkan::Texture2DArray *,::hgl::render::vulkan::Buffer *buf,                       const RectScope2ui &,         const uint32_t base_layer,const uint32_t layer_count,VkPipelineStageFlags2=VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);

    /// 整条 mip 链逐层拷入（源 buffer 布局 = .Tex2D 文件内的 level0..level(n-1) 连续排列）
    bool ChangeTexture2DArrayMipmaps(::hgl::render::vulkan::Texture2DArray *,::hgl::render::vulkan::Buffer *buf,const VkExtent3D &extent,const uint32_t top_mipmap_bytes,const uint32_t base_layer,const uint32_t layer_count=1,VkPipelineStageFlags2=VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);

private:
    /**
     * @brief 纹理的**物理销毁**与缓存簿记：只对本管理器与 `RenderTargetManager` 开放。
     *
     * 业务层（示例、系统、材质）不得调用。释放一张纹理有三条正当路径：
     * ① 句柄退休 `RetireTextureAsset()` + `PumpTextureRetirement()`；
     * ② 份额最后归还（`AcquireTextureShare` 的 share 析构）→ 凭据退休簿；
     * ③ 关闭期 `Release()` 的整表仲裁。
     *
     * `Destory` 会把纹理泊进待删队列、注销 bindless 槽、并把壳体交进凭据退休簿
     * —— 它是**引擎侧**的执行器，不是业务层的释放接口。
     */
    void Release(::hgl::render::vulkan::Texture *);
    void Destory(::hgl::render::vulkan::Texture *tex);

    /// 由 `TextureCreateInfo` 承载的临时建像描述不归调用方，统一在此回收。
    void Clear(::hgl::render::vulkan::TextureCreateInfo *);

    /// 测试专用访问器（定义在 src/ecs/tests/LifecycleTestAccess.h）。
    friend struct TextureManagerTestAccess;

protected:
    /// 渲染目标管理器拥有自己创建的那批纹理（独占，无外部份额）。
    friend class RenderTargetManager;
    friend class TextureMipStreamer;

    friend class GraphicsContext;
    friend class SwapchainModule;
    /// 上传回调 / 模板加载器无法成为 friend：经内部访问器进入（见 detail 头）。
    friend struct TextureLifecycleAccess;

private:    // T-2：物理销毁执行器只对下列持有者开放

    /**
     * @brief 丢弃一张**从未发布**的上传目标纹理（异步上传回滚专用）。
     *
     * 只接受「本管理器在上传队列里建出来、尚未登记 filename 缓存、且没有在世
     * 份额」的纹理。任一条件不成立即 fail-closed 拒绝并返回 false —— 已发布
     * 的纹理必须走句柄退休，不能用这个入口。
     *
     * T-2：只对上传车道（`VkTextureLoader`）、流式系统与 `TextureManagerTestAccess`
     * 开放；业务层没有「砸掉一张纹理」的第二条路。
     */
    bool DiscardUnpublishedTexture(::hgl::render::vulkan::Texture *tex);

    /// 物理删除一个由本管理器创建的纹理（`TextureOwner` 契约；见 `Destory` 注释）。
    /// T-2：经基类 `VKTextureOwner` 契约调用仍然有效，直连 `TextureManager*` 不再可见。
    bool DestroyOwnedTexture(::hgl::render::vulkan::Texture *tex) override;

    /**
     * @brief 关闭期销毁一个由本管理器创建的纹理（**调用方必须已证明设备静默**）。
     *
     * 与 `Destory` 的差别只有两点，都是因为「关闭期的事实已经成立，而不是待证明」：
     * ① 不读提交凭据时钟 —— 该时钟是对渲染目标队列的裸借用，世界关闭时已悬垂，
     *    在模块释放阶段解引用它就是 AV；
     * ② 不逐个注销 bindless 槽 —— bindless 管理器随设备一起销毁。
     *
     * 只允许两处调用：`GraphicsContext` 的模块关闭期，以及各模块自己的
     * `Release()`（此时设备静默已由关闭协议写入闸门）。
     *
     * T-3：本入口自带 `IsQuiesceProven()` 断言 —— 静默未证明时拒绝并记账
     * （`shutdown_texture_refusals_`），绝不用「走到关闭流程了」冒充完成证明。
     */
    bool DestroyOwnedTextureOnShutdown(::hgl::render::vulkan::Texture *tex);

public:
    /**
     * 该纹理的 bindless 句柄是否仍被**任何材质纹理引用行**引用（c24d）。
     *
     * 这是材质采样路径上唯一的退休证据来源，理由见
     * `MaterialTextureReferencePool::ReferencesTextureHandle`：bindless 材质采样由
     * 着色器按行号间接寻址，无法在录制期登记成命令单元用途（`ResourceUseSet` 还有
     * 48 槽编译期硬上限），所以「谁在用这张图」只能去问行本身。
     *
     * @return false 也表示「无据可查」（未接上下文 / 无句柄 / 未接 SSBO 注册表）：
     *         调用方按接线前行为处理，不得据此声称覆盖完整。
     */
    bool HasLiveMaterialTextureReferences(const ::hgl::render::vulkan::Texture *tex) const;

    // ── 纹理资产份额（c24c-texture-shares）────────────────────────────────────
    //
    // 「谁还在用这张纹理」这一问题此前只有三条答案：借用计数（描述符写入窗口）、
    // 材质行可达性（c24d）、以及**纯粹靠谁创建谁持有**。最后一条对天空/IBL 这类
    // 「句柄直接进 env profile」的消费者完全不可查 —— 本组接口补的就是它。
    //
    // 契约与 `BufferManager` 的份额一致：份额**不是**完成证明、不拥有载荷、不替代
    // 退休队列；它只让「还有消费者在世」成为可查询事实，并在最后一份归还时把退休
    // 请求交给凭据退休簿。

    /// 注入份额注册表（非拥有）+ 安装最后归还钩子。重复调用幂等。
    void SetTextureHolders(ResourceHolderRegistry<TextureAssetTag> *registry);

    /// 为某资产句柄取得一份份额。句柄无效 / 未接上下文 / 容量耗尽 ⇒ 失败（fail-closed）。
    bool AcquireTextureShare(const TextureHandle handle,
                             ResourceHolderShare<TextureAssetTag> &out_share);

    /// 该句柄当前是否还有在世份额（无份额注册表 ⇒ 恒 false，保持接线前行为）。
    bool HasTextureShares(const TextureHandle handle) const;

    /// 在世份额总数（诊断/关闭报告用；无注册表 ⇒ 0）。
    uint32 GetTextureLiveShareCount() const;

    void Release() override;

public: // Load

    ::hgl::render::vulkan::Texture2D *         LoadTexture2D(const OSString &,bool auto_mipmaps=false);
    uint64_t            LoadTexture2DAsync(const OSString &filename,
                                           bool auto_mipmaps = false,
                                           UploadPriority priority = UploadPriority::Normal,
                                           uint32_t bindless_handle = 0,
                                           void (*callback)(GpuUploadTask *, void *) = nullptr,
                                           void *user_data = nullptr);
    ::hgl::render::vulkan::TextureCube *       LoadTextureCube(const OSString &,bool auto_mipmaps=false);

    ::hgl::render::vulkan::Texture2DArray *    CreateTexture2DArray(const AnsiString &name,const uint32_t width,const uint32_t height,const uint32_t layer,const VkFormat &fmt,const uint32_t mip_levels=1);
    bool                LoadTexture2DArray(::hgl::render::vulkan::Texture2DArray *,const uint32_t layer,const OSString &);
    bool                GenerateTexture2DArrayMipmaps(::hgl::render::vulkan::Texture2DArray *,const uint32_t layer);

    /**
     * @brief 按层装配规约建一张 2D 数组（同步完成装配并上传）。
     *
     * 尺寸/格式取自**第 0 层**，因此规约里不写；任一层失败整张数组作废（尺寸格式已定死，
     * 缺层的采样结果不可信）。成功返回的数组已进 `texture_set`（由管理器拥有）。
     */
    ::hgl::render::vulkan::Texture2DArray *    BuildTextureArray(const TextureArraySpec &spec);

public: // Progressive Mip streaming
    /// 创建固定分配尺寸的空图像；所有 Mip 初始未初始化，由 UploadTextureMipRange 填充。
    ::hgl::render::vulkan::Texture2D *CreateStreamingTexture2D(const U8String &name,uint32 width,uint32 height,
                                           VkFormat format,uint32 mip_count);
    ::hgl::render::vulkan::TextureCube *CreateStreamingTextureCube(const U8String &name,uint32 width,uint32 height,
                                                 VkFormat format,uint32 mip_count);
    /// 上传一个连续完整 Mip 子集。pixels 为紧凑源数据，base_mip 为图像内的目标级。
    uint64 UploadTextureMipRange(::hgl::render::vulkan::Texture *texture,const void *pixels,uint64 bytes,
                                 uint32 base_mip,uint32 mip_count,
                                 UploadPriority priority=UploadPriority::Normal,
                                 void (*callback)(GpuUploadTask *,void *)=nullptr,
                                 void *user_data=nullptr,
                                 uint32 source_width=0,uint32 source_height=0,
                                 uint32 source_first_level_bytes=0,
                                 uint32 layer_base=0,uint32 layer_count=0,
                                 uint32 upload_offset_y=0,uint32 upload_width=0,uint32 upload_height=0);

public: // Async Upload Queue

    GpuUploadQueue *GetUploadQueue() { return upload_queue; }

    /**
     * 关闭上传队列（可失败，R1-a）。
     *
     * `BlockedNotProven` ⇒ 队列连同命令缓冲/传输环/在飞任务/staging 全部保留，
     * 本管理器**不得**继续销毁纹理，关闭方应据此阻塞并可重试。
     * `Closed` / `AlreadyClosed` ⇒ 队列已释放，可继续后续清理。
     */
    GpuUploadQueue::CloseResult CloseUploadQueueForShutdown();

    /// 上一次关闭是否因静默未证明而被阻塞（诊断/关闭报告用）
    bool HasUnprovenUploadClose() const { return upload_close_blocked; }

    uint64_t CreateTexture2DAsync(::hgl::render::vulkan::TextureCreateInfo *tci,
                                 UploadPriority priority = UploadPriority::Normal,
                                 uint32_t bindless_handle = 0,
                                 void (*callback)(GpuUploadTask *, void *) = nullptr,
                                 void *user_data = nullptr,
                                 bool staging_reclaimed_by_caller = false);

    /// 创建立方纹理并异步提交六面/多 mip 上传（tci->buffer 为完整 .TexCube 像素区起始）。
    uint64_t CreateTextureCubeAsync(::hgl::render::vulkan::TextureCreateInfo *tci,
                                    UploadPriority priority = UploadPriority::Normal,
                                    uint32_t bindless_handle = 0,
                                    void (*callback)(GpuUploadTask *, void *) = nullptr,
                                    void *user_data = nullptr,
                                    bool staging_reclaimed_by_caller = false);

    /// 向已创建的 Texture2DArray 指定层异步提交一层 2D mip 链（不重建图像）。
    uint64_t CreateTexture2DArrayLayerAsync(::hgl::render::vulkan::Texture2DArray *array,
                                            uint32_t layer,
                                            ::hgl::render::vulkan::TextureCreateInfo *tci,
                                            UploadPriority priority = UploadPriority::Normal,
                                            void (*callback)(GpuUploadTask *, void *) = nullptr,
                                            void *user_data = nullptr,
                                            bool staging_reclaimed_by_caller = false);

    bool CancelUpload(uint64_t task_id);
    UploadTaskState GetUploadState(uint64_t task_id);
    void WaitUpload(uint64_t task_id);

    /**
     * 每帧泵：推进 bindless 退休槽回收与待删纹理真删，再驱动上传队列。
     *
     * 回收一律按**凭据时钟**（R3-G）：`retire_clock_queue` 的
     * `GetProvenCompletedSerial()` 水位；没有水位（0）时一个都不收。
     */
    void UpdateUploadQueue(::hgl::render::vulkan::BindlessTextureManager *bindless_mgr = nullptr);

    // ── 候选整图上传事务（sc-texsync）────────────────────────────────────
    //
    // 孤立于旧图的候选图 + 受管 CPU 快照 + staging；只在候选图上录制/提交，
    // 真实 token/证据证明完成后才允许原子发布。完全由调用方提供整图快照
    // （CPU 权威副本与逻辑修订归 sc-tex 层）；本组不声称自动支持所有数组。

    /// 准备候选上传；返回事务 id（0 = 拒绝，参数/预算/串行化/规格均显式失败）。
    uint64_t BeginTextureCandidateUpload(::hgl::render::vulkan::Texture2DArray *target,
                                         const void *pixels,uint64_t bytes,
                                         uint64_t expected_base_revision,
                                         TextureCandidatePublishFn publish_hook = nullptr,
                                         void *publish_user = nullptr,
                                         const char *reason = nullptr);

    /// 录制候选专属拷贝并真实提交。确定性未提交立即确认丢弃；失败/未知隔离保留。
    TextureCandidateSubmitOutcome SubmitTextureCandidateUpload(uint64_t upload_id,const char **out_reason = nullptr);

    /// 查询单个/全部候选；Complete 后释放 staging/CPU 快照/命令缓冲，保留候选图。
    TextureCandidateState PollTextureCandidateUpload(uint64_t upload_id);
    int PollTextureCandidateUploads();

    /// 在发布边界复核完成证据、目标身份、基准修订与规格，然后调用发布钩子。
    TextureCandidatePublishOutcome PublishTextureCandidateUpload(uint64_t upload_id,const char **out_reason = nullptr);

    /// 主动丢弃 Prepared/Complete 候选（Submitted/Quarantined/Published 拒绝）。
    bool DiscardTextureCandidateUpload(uint64_t upload_id,const char *reason = nullptr);

    /// 未知完成隔离只能在设备静默/丢失被证明后收口并释放资源。
    bool FinalizeQuarantinedTextureCandidateUpload(uint64_t upload_id,bool device_quiesce_proven,
                                                   const char *reason = nullptr);

    /// 移除 Discarded/Published 终态记录（Published 记录会销毁候选图，调用方须确认已解绑）。
    bool ReleaseTextureCandidateUpload(uint64_t upload_id,const char *reason = nullptr);

    bool GetTextureCandidateUploadInfo(uint64_t upload_id,TextureCandidateUploadInfo &out) const;
    ::hgl::render::vulkan::Texture2DArray *GetTextureCandidateImage(uint64_t upload_id) const;

    uint32 CountTextureCandidateUploads() const;
    uint32 CountQuarantinedTextureCandidateUploads() const;
    VkDeviceSize GetTextureCandidateUploadBytes() const { return candidate_upload_used_bytes_; }
    void SetTextureCandidateUploadBudgetBytes(const VkDeviceSize bytes) { candidate_upload_budget_bytes_ = bytes; }

    // ── CPU 权威程序纹理数组（sc-tex）────────────────────────────────────
    // 仅本功能登记的数组保存逐层/逐 mip 完整 CPU 像素快照；热改先复制逻辑
    // 快照并修改目标部分，整个候选图上传完成后由发布钩子原子切换绑定与修订。

    bool RegisterProgramTextureArray(::hgl::render::vulkan::Texture2DArray *target,
                                     const void *pixels,uint64_t bytes,
                                     const char **out_reason = nullptr);
    bool GetProgramTextureArrayInfo(const ::hgl::render::vulkan::Texture2DArray *target,
                                    ProgramTextureArrayInfo &out) const;
    bool CopyProgramTextureArraySnapshot(const ::hgl::render::vulkan::Texture2DArray *target,
                                         ValueArray<uint8_t> &out_pixels) const;
    uint64_t BeginProgramTextureArrayInitialUpload(::hgl::render::vulkan::Texture2DArray *target,
                                                   uint64_t expected_base_revision,
                                                   const char **out_reason = nullptr);
    uint64_t BeginProgramTextureArrayUpdate(::hgl::render::vulkan::Texture2DArray *target,
                                            uint64_t expected_base_revision,
                                            const ProgramTextureArrayWrite *writes,
                                            uint32_t write_count,
                                            const char **out_reason = nullptr);
    void ReleaseProgramTextureArray(::hgl::render::vulkan::Texture2DArray *target);

    /**
     * 绑定退休时钟来源（主图形队列）。
     *
     * 图层拿不到「当前 RenderTarget」，只能由持有它的 ecs 侧注入；且 RenderTarget
     * 可能在 resize 后重建 ⇒ 调用方**每帧重设**（幂等，代价一次指针赋值）。
     * 传 nullptr = 解绑：运行期退回永久 pin，纹理只在关闭静默点回收。
     * 与 `GeometryAssetRegistry::SetRetireClockQueue` 同一约定。
     */
    void SetRetireClockQueue(::hgl::render::vulkan::Queue *queue){retire_clock_queue=queue;}
    ::hgl::render::vulkan::Queue *GetRetireClockQueue()const{return retire_clock_queue;}

public: // ImageView（c21-images）

    /// 生产解析入口：借用期内物理销毁被推迟。
    ::hgl::render::vulkan::ImageViewBorrow BorrowImageView(const ImageViewHandle handle)
    {
        return ::hgl::render::vulkan::ImageViewBorrow::Borrow(image_view_slots, handle);
    }

    bool IsImageViewAlive(const ImageViewHandle handle) const { return image_view_slots.IsAlive(handle); }

    uint32 GetImageViewLiveCount() const { return static_cast<uint32>(image_view_slots.GetStats().live_count); }
    uint32 GetImageViewBorrowedCount() const { return image_view_slots.BorrowedSlotCount(); }

    /// 收割「借用已全部归还」的推迟视图（帧边界/关闭调用）。
    void DrainDeferredImageViews();


public: // TileData

    TileData *CreateTileData(const VkFormat video_format,const uint width,const uint height,const uint count);          ///<创建一个Tile数据集

public: // TextureAsset

    /**
     * 取（无则建）文件名对应的纹理句柄。
     *
     * 同一个文件、来源类型和 mipmap 设置只创建一个句柄 ⇒ 多个材质
     * 共享同一份「未加载 / 加载中 / 就绪」状态，也只会有一次读盘与一次上传。
     * 返回的句柄**初始为 `MetaOnly`**（只有文件名），由 `TextureStreamingSystem`
     * 驱动异步加载；也可以直接调用 `LoadPayload()` 走同步路径。
     *
     * T2：入口只交付 `TextureHandle`，失败返回**无效句柄**（不建半成品）。
     * 资产始终归本表所有；需要指针就地 `ResolveTextureAsset()` 取临时借用，
     * **不得**把解析出的裸指针存进字段跨帧持有（要跨帧就存句柄）。
     */
    TextureHandle CreateTextureAsset(const OSString &filename,bool auto_mipmaps=false);
    TextureHandle CreateMipStreamingTextureAsset(const OSString &filename,const TextureMipPolicy &policy);
    TextureMipStreamer *GetMipStreamer();
    void ShutdownMipStreamer(LoadedFileManager *load_manager);

    /// 把一张已就绪的纹理包装成句柄（不入文件名去重表：按一次性句柄处理，仍归本表所有）
    TextureHandle WrapTextureAsset(::hgl::render::vulkan::Texture *texture);

    /**
     * 取（无则建）某个 RenderTarget 附件对应的纹理句柄（`rt:<target>[:<attachment>]`）。
     *
     * 与 `CreateTextureAsset` 共享同一张句柄表：材质侧写 `CreateTextureAsset(OS_TEXT("rt:GBuffer:depth"))`
     * 与 `RenderTargetManager` 内部按 (target, attachment) 查找走的是**同一个句柄**，
     * 因此附件重建后不需要任何一方重新装配材质。
     */
    TextureHandle GetOrCreateRenderTargetAsset(const OSString &target,const OSString &attachment);

    /**
     * @brief 按层装配规约取/建一张 2D 数组句柄。
     *
     * 同一 URI 文本只建一个句柄；装配（读 TOML + 逐层上传）在**第一次调用时就完成**，
     * 因此返回的句柄已经是 `Resident`。装配失败返回无效句柄（不建半成品句柄）。
     */
    TextureHandle GetOrCreateTextureArrayAsset(const TextureURI &uri);

    /// @name 普通 Texture2DArray 的生产异步操作（TextureStreamingSystem 驱动读取）
    /// 操作由管理侧持有并代次化；IO/GPU 回调按 operation_id + request/task
    /// 凭据结算。ECS 不应复制层状态或销毁共享数组。
    /// @{
    uint64 StartTextureArrayOperation(const TextureHandle handle,const OSString &spec_path);
    bool BindTextureArraySpecRequest(uint64 operation_id,uint64 request_id);
    bool OnTextureArraySpecLoaded(uint64 operation_id,uint64 request_id,
                                  const void *data,int64 size);
    bool AcquireTextureArrayLayer(uint64 operation_id,uint32 max_busy_layers,
                                  uint32 &out_layer,OSString &out_uri);
    void BindTextureArrayLayerRequest(uint64 operation_id,uint32 layer,uint64 request_id);
    void OnTextureArrayLayerRequestRefused(uint64 operation_id,uint32 layer);
    bool OnTextureArrayLayerLoaded(uint64 operation_id,uint32 layer,uint64 request_id,
                                   const void *data,int64 size);
    void OnTextureArrayRequestFailed(uint64 operation_id,uint64 request_id,
                                     uint32 layer,bool is_spec);
    void OnTextureArrayRequestCancelled(uint64 operation_id,uint64 request_id,
                                        bool is_spec);
    bool GetActiveTextureArrayOperation(const TextureHandle handle,uint64 &out_id) const;
    uint32 CountTextureArrayOperations() const { return array_operations_.GetCount(); }
    /// 诊断/取消入口：查询指定层当前登记的 GPU 上传任务编号（0 表示无）。
    uint64 GetTextureArrayLayerTask(uint64 operation_id,uint32 layer) const;
    /// 关闭准入：终止全部未完成操作并取消除队 GPU 任务；回调仍按凭据结算。
    void StopTextureArrayOperations();
    /// @}

    /// 按 (target, attachment) 查已有句柄（不做规范化，名字与 `RenderTargetDesc::name` 一致）
    TextureHandle FindRenderTargetAsset(const OSString &target,const OSString &attachment)const;

    /// 附件纹理已创建/重建：绑定到所有相关句柄。返回绑定的句柄数。
    int BindRenderTargetTextures(const OSString &target,::hgl::render::vulkan::Texture *texture,const OSString &attachment);

    /// 附件纹理即将销毁：把所有相关句柄退回 `MetaOnly`
    void UnbindRenderTargetTextures(const OSString &target);

    /// RT 附件绑定修订号：变化后引用 `rt:` 纹理的材质必须重新物化绑定。
    uint64_t GetRenderTargetBindingRevision()const{return render_target_binding_revision;}

    /**
     * 生产方声明「这个 RenderTarget 的内容已经画出来了」：把该目标下所有句柄的内容
     * 就绪位置位。返回置位的句柄数（0 表示调用方还没建过句柄 —— 不是错误）。
     *
     * 幂等：重复调用不会重复置位。RT 重建会经 `UnbindRenderTargetTextures` 清零。
     */
    int MarkRenderTargetContentReady(const OSString &target);

    /**
     * T2：句柄表的只读**句柄**视图（流式系统逐帧扫描 `MetaOnly` 句柄用），返回句柄数。
     *
     * 传入复用缓冲可避免逐帧分配；表**独占**这些指针，调用方需要资产时逐条
     * `ResolveTextureAsset()` 取临时借用，不得把解析结果存下来跨帧使用。
     */
    int GetTextureAssetHandles(ValueArray<TextureHandle> &out)const
    {
        return texture_asset_table.SnapshotHandles(out);
    }

    /// T2：在表句柄数（诊断/记账用）。原先取整个容器只为了 `.GetCount()` 的写法改走这里。
    int GetTextureAssetCount()const
    {
        return texture_asset_table.GetAssetCount();
    }

    /// C03 用途证据门（转发到 `TextureAssetTable`）：注入用途索引来源。
    /// 由 `GraphicsContext` 在挂接上下文后调用（见 `OnGraphicsContextChanged`）。
    void SetTextureUseIndexProvider(void *user, TextureAssetTable::UseIndexProvider provider)
    {
        texture_asset_table.SetUseIndexProvider(user, provider);
    }

    /// 由 `GraphicsContext` 挂接凭据退休请求簿（非拥有，簿归上下文所有）。
    void SetCredentialRetireBook(CredentialRetireBook *book){credential_retire_book=book;}
    CredentialRetireBook *GetCredentialRetireBook()const{return credential_retire_book;}

    /// 由 Texture 本体反查资产句柄（只读）；不在表中返回无效句柄。
    TextureHandle FindTextureAssetHandleByTexture(const ::hgl::render::vulkan::Texture *tex)const
    {
        return texture_asset_table.FindHandleByTexture(tex);
    }

    // ── 代际句柄（P2-1）────────────────────────────────────────────────────
    //
    // 跨帧持有 `TextureAsset*` 会在句柄表 `ReleaseAll()` 后悬空。改为持有
    // `TextureHandle`：表释放时先让全部句柄失效，此后 `ResolveTextureAsset()`
    // 一律返回 nullptr，消费方必须 fail-closed（不强解引用）。
    //
    // 注意：句柄只在**本管理器实例**内有意义（kind + 槽位 + 代际 + 设备代际），
    // 不能跨 GraphicsContext 传递。

    /// 由资产反查句柄；不在表中（或已释放）返回无效句柄。
    TextureHandle GetTextureHandle(const TextureAsset *asset) const;

    /// 由句柄解析资产；失效（已释放 / 设备换代 / 非本表）返回 nullptr。
    TextureAsset *ResolveTextureAsset(const TextureHandle handle) const;

    /// 由资源身份（`texfile:`/`rtex:`/`texarray:`/`texid:` 等）查找当前活句柄。
    TextureHandle FindTextureAssetHandleByResourceId(const U8String &resource_id) const;
    TextureHandle FindTextureAssetHandleByResourceId(const char *resource_id_utf8) const;

    /// 由资源身份解析资产（临时借用）；不存在/已释放/已换代返回 nullptr。
    TextureAsset *ResolveTextureAssetByResourceId(const U8String &resource_id) const;
    TextureAsset *ResolveTextureAssetByResourceId(const char *resource_id_utf8) const;

    // ── 异步读盘请求索引（T3c）──────────────────────────────────────────
    //
    // 消费者（`TextureStreamingSystem`）按 request_id 反查句柄，并按在途数判定工作量；
    // 索引本体在表里（身份权威处），这些口只是转发。

    /// 标记「已提交异步读取」并登记 request_id → 句柄
    bool MarkTextureAssetAsyncRequested(TextureHandle handle, uint64_t request_id);

    /// 撤销「已提交」标记（失败或取消）并摘掉索引
    bool ClearTextureAssetAsyncRequest(TextureHandle handle);

    /// 按 request_id 反查仍在途的句柄；陈旧返回无效句柄
    TextureHandle FindTextureAssetByRequest(uint64_t request_id) const;

    /// 在途请求数（O(在途数)）
    int GetTextureAssetAsyncRequestCount() const;

    /// T3c：整表句柄的只读视图（不拷贝、不分配）；消费方逐帧扫描用它
    const ValueArray<TextureHandle> &GetTextureAssetHandlesView() const
    {
        return texture_asset_table.GetHandles();
    }

    // ── GPU 上传任务索引（T4）────────────────────────────────────────────
    //
    // 上传任务的 `user_data` 只放本管理器；任务带 `task_id`，回调按 id 回表取句柄，
    // 再解析成**临时借用**。回调因此不持裸壳体指针。

    /// 登记「task_id 这趟上传完成后回填哪个句柄」
    bool RegisterTextureUploadTask(uint64_t task_id, TextureHandle handle);

    /// 取走（并注销）task_id 对应的句柄；未登记返回无效句柄
    TextureHandle TakeTextureUploadHandle(uint64_t task_id);
    uint32 CountPendingUploadsForTexture(const ::hgl::render::vulkan::Texture *texture) const;

    /// 句柄槽表统计快照（P4-1 遥测消费）。
    GenerationalSlotMap<TextureAssetTag, TextureAsset>::Stats GetTextureHandleStats() const;

    // ── rh7-texture-retire：逐资产凭据化退役（转发到 TextureAssetTable） ──
    //
    // 本组是薄封装，语义与拒绝条件见 `TextureAssetTable::RetireTextureAsset`。
    // 生产调用者尚未接线（归 rh7-unpin-gate）：这里的入口只保证「有路可走」。
    // `Destory` / `UpdateUploadQueue` 已在 rh7-texture-bindless-clock-migration
    // 迁到提交凭据时钟（R3-G，见 TextureRetireClock.h），不再是帧计数；
    // 但它们走的仍是「提交计数 + 宽限」的有界阈值，不是不可变提交 token 租约。
    bool RetireTextureAsset(TextureHandle handle, const ::hgl::render::vulkan::GpuSubmissionToken &token, const char *reason = nullptr);
    bool RetireTextureAssetOnQuiesce(TextureHandle handle, bool quiesce_proven, const char *reason = nullptr);
    int PumpTextureRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);
    uint32 PendingTextureRetirementCount() const;
    ::hgl::render::vulkan::DeferredRetirementQueue::Stats GetTextureRetirementStats() const;

    /**
     * 按文件名查**已就绪**的纹理（`LoadTexture2D`/`LoadTextureCube` 用过的同一张）。

     * 流式系统在发起读盘前先用它收敛：如果同步路径早已加载过同一个文件，
     * 直接把那张纹理交给句柄，不重复读盘、不重复建纹理。
     * 仅查找 2D 纹理，查找键与 `LoadTexture2D` 完全一致（原样比较，不做规范化），
     * 保证「查得到」与「命中缓存」是同一个判据。
     */
    ::hgl::render::vulkan::Texture *FindTextureByFilename(const OSString &filename,bool auto_mipmaps=false)const;

    /// 流式加载完成后回填「文件名 → 纹理」，让后续 `LoadTexture2D` 命中同一张（不重复创建）。
    /// 同文件名已映射到别的纹理时不覆盖（先到者优先），返回 false。
    bool RegisterTextureFilename(const OSString &filename,::hgl::render::vulkan::Texture *texture,bool auto_mipmaps=false);

    /// Cube 版的查找/回填（与 texture_cube_by_filename 同表，供异步流送认领/登记）。
    ::hgl::render::vulkan::Texture *FindCubeTextureByFilename(const OSString &filename,bool auto_mipmaps=false)const;
    bool RegisterCubeTextureFilename(const OSString &filename,::hgl::render::vulkan::Texture *texture,bool auto_mipmaps=false);

};//class TextureManager
}//namespace hgl::scene
