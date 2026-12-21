#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/render/vulkan/VKFramebuffer.h>
#include<hgl/render/vulkan/VKSwapchain.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/contracts/EnvironmentProfile.h>   // EnvProfileID：后端无关契约
#include<hgl/render/contracts/ViewportInfo.h>
#include<hgl/color/Color4f.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/pipeline/VKPipeline.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/VKSyncTrace.h>   // SyncSubmitStatus：R3 队列提交结果的结构化状态
#include<hgl/render/vulkan/VKSubmitResult.h> // SubmitResult：R3-B 结构化提交结果（含 token/reason/identity）
#include<hgl/render/vulkan/VKSubmissionToken.h> // C4-A：不可变 queue-submit 凭据
#include<hgl/render/vulkan/VkContractAliases.h>
//#include<iostream>

namespace hgl::render::vulkan{

class Device; // Forward declaration

// Dynamic Rendering 附件描述：image view + format + 布局
// （替代传统 render pass 的 attachment 声明——渲染循环直接据此构造 VkRenderingInfoKHR）
struct RenderingAttachment
{
    VkImageView     image_view = VK_NULL_HANDLE;
    VkFormat        format = VK_FORMAT_UNDEFINED;
    VkImageLayout   initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout   final_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    const bool IsValid()const{return image_view!=VK_NULL_HANDLE;}
};

/**
 * 附件的资源身份：**必须**来自纹理本体的登记句柄（`TextureObjectTag` 域）。
 *
 * 旧实现以 `Texture::GetUniqueID()` 作 owner、generation 固定 0：那是一个进程内
 * 计数器，不在任何注册域里，与 buffer 对象序号、同步描述 id 共用同一数字空间，
 * 且代际 0 恰好是「无效身份」的保留值。现在改为：
 *   - 纹理在创建时由 `TextureManager` 登记并绑定本体句柄；
 *   - 未登记 ⇒ 返回**空身份**，账本与事务一律 fail-closed 拒绝（不会静默记账）；
 *   - 重建（resize）得到新对象 ⇒ 新槽位/新代际 ⇒ 旧身份自然不命中。
 */
inline ResourceIdentity MakeAttachmentResourceIdentity(Texture2D *tex)
{
    if(!tex)
        return ResourceIdentity();

    return MakeResourceIdentity(tex->GetHandle());
}

class IRenderTarget
{
protected:

    Device *      device = nullptr;   ///< 只持设备：RT 不需要知道 ECS 世界的存在

    VkExtent2D extent;
    ViewportInfo viewport_info;

    // 环境选择：本 RT 使用哪个环境 Profile（数据归 EnvironmentManager，
    // RT 只持引用；未设置即 default）。绑定由 RDBS 每帧按此解析。
    EnvProfileID env_profile = kEnvProfileDefault;

    // 清屏色：标准化后以 RT 上这份为权威（原散落在 WorkObject / ECSContext /
    // RenderSystemCore 三处；阶段 C 收敛为统一从 RT 读取）
    Color4f clear_color{0,0,0,1};

public:

    void SetEnvironmentProfile(EnvProfileID id) { env_profile = id; }
    EnvProfileID GetEnvironmentProfile() const { return env_profile; }

    void SetClearColor(const Color4f &color) { clear_color = color; }
    const Color4f &GetClearColor() const { return clear_color; }

    /// RT-3：只有管理侧可以销毁（见 protected 析构处的说明）。
    friend class ::hgl::scene::RenderTargetManager;
    friend class ::hgl::scene::SwapchainModule;

    Device *      GetDevice           ()const;
    VkDevice            GetVkDevice         ()const;

    const   VkExtent2D &GetExtent       ()const{return extent;}

    virtual uint32_t    GetColorCount   ()=0;
    virtual bool        hasDepth        ()=0;

public:

    void OnResize(const VkExtent2D &ext);

public:

    IRenderTarget(Device *,const VkExtent2D &);

protected:

    /**
     * RT-3：析构收为 protected —— 渲染目标的物理销毁权只在
     * `RenderTargetManager`（离屏）与 `SwapchainModule`（交换链）。
     *
     * 业务层拿到的只有 `RenderTargetOwnership`（提交释放意图）与
     * `RenderTargetBorrow`（带租约的使用权），两者都不含销毁权；因此
     * 「谁能 delete 一个 RT」这个问题在此收成唯一答案。
     */
    virtual ~IRenderTarget();

public:

    virtual Framebuffer *       GetFramebuffer  ()=0;
    virtual RenderPass *        GetRenderPass   ()=0;

    virtual Texture2D *         GetColorTexture (const int index=0)=0;
    virtual Texture2D *         GetDepthTexture ()=0;

    // Dynamic Rendering 附件（index 越界返回 invalid）
    virtual RenderingAttachment GetColorAttachment(const int index=0)
    {
        RenderingAttachment att;
        Texture2D *tex=GetColorTexture(index);
        if(!tex)
            return att;
        att.image_view=tex->GetVulkanImageView();
        att.format=tex->GetFormat();
        return att;
    }
    virtual RenderingAttachment GetDepthAttachment()
    {
        RenderingAttachment att;
        Texture2D *tex=GetDepthTexture();
        if(!tex)
            return att;
        att.image_view=tex->GetVulkanImageView();
        att.format=tex->GetFormat();
        att.final_layout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        return att;
    }

public: // Command Buffer

    virtual Queue *       GetQueue            ()=0;

    virtual RenderCmdBuffer *   GetRenderCmdBuffer  ()=0;

    /// 提交本 RT。`extra_waits` 为调用方提供的额外等待列表（A1：主帧提交等本帧各离屏 RT
    /// 的车道值；离屏提交等主帧车道 / 上传完成）；实现内部的固有等待（交换链
    /// image_available、上传信号量）由各实现自行追加。
    virtual bool                Submit              (const SemaphoreSubmit *extra_waits,uint32_t extra_wait_count)=0;

    virtual bool                Submit              (){return Submit(nullptr,0);}

    /**
    * R3-B：结构化提交入口（契约 §4.1）。
    *
    * 返回队列提交的真实结果，并区分「驱动调用确定未发生 / 可能已发生但失败 /
    * 不可判定 / 成功」。默认实现是**适配层**：沿用子类 `Submit()` 的真实返回值 +
    * 本次 Submit 期间由 `BeginQueueSubmit/PublishQueueSubmission/ClearQueueSubmission`
    * 发布的状态与 token（同一次调用的证据，不是事后重新组装）。
    * 尚未接线的实现保持旧语义；已接线的实现（R3-C/R3-D）覆写本函数给出带
    * `reason` 的确定性结果。
    */
    virtual SubmitResult        SubmitDetailed      (const SemaphoreSubmit *extra_waits,uint32_t extra_wait_count)
    {
        const bool ok = Submit(extra_waits,extra_wait_count);
        const GpuSubmissionToken &submission = GetLastQueueSubmission();

        return SubmitResult::FromLegacy(ok,queue_submit_status,submission,
                                        submission.queue_instance,"legacy-submit-adapter");
    }

    SubmitResult                SubmitDetailed      (){return SubmitDetailed(nullptr,0);}

    /// R3：最近一次 Submit 的**队列提交**真实结果（与 present / 交换链重建分离）。
    /// bool 返回值保持"综合帧结果"的历史语义；需要区分队列/present 成败的调用方
    /// （trace、剔除历史提交、R2 状态发布）读本状态。
    ///  - `Submitted`    : vkQueueSubmit 成功（GPU 是否执行完仍是另一回事）；
    ///  - `Failed`       : vkQueueSubmit 失败；
    ///  - `NotSubmitted` : 未走到队列提交（前置校验拒绝等）；
    ///  - `Unknown`      : 本实现不跟踪（从未调用 Submit 等）。
    SyncSubmitStatus            LastQueueSubmitStatus()const{return queue_submit_status;}

    /**
    * R3-D：最近一次 Submit 里 **present 阶段**是否否定了本帧（A3：present 与队列提交分开记账）。
    *   - 交换链实现：present 返回 VK_SUCCESS / VK_SUBOPTIMAL_KHR ⇒ true，其余 ⇒ false；
    *    未走到 present（队列失败、前置拒绝）⇒ 本帧从未 present，按 true 处理，
    *    综合结果由 `SubmitDetailed().IsSubmitted()` 决定。
    *  - 无 present 的实现（离屏等）恒为 true。
    * 调用方据此还原旧的「综合帧结果」bool 语义：
    * `ok = SubmitDetailed(...).IsSubmitted() && LastPresentOk()`。
    */
    virtual bool                LastPresentOk         ()const{return true;}

protected:

    ///< Submit() 入口复位为 NotSubmitted；队列提交成功/失败路径改写为 Submitted/Failed
    SyncSubmitStatus queue_submit_status = SyncSubmitStatus::Unknown;

    /// C4-A：最近一次**真实 vkQueueSubmit 成功**的凭据。
    /// 只在提交成功瞬间发布；present 失败、交换链重建、current_slot 前进都不改写。
    GpuSubmissionToken last_queue_submission{};

    /// Submit() 入口：清空上一轮的 token，状态回到 NotSubmitted。
    void BeginQueueSubmit()
    {
        last_queue_submission.Reset();
        queue_submit_status = SyncSubmitStatus::NotSubmitted;
    }

    /// 队列提交成功：token 与 status 必须成对发布。
    void PublishQueueSubmission(const GpuSubmissionToken &token)
    {
        if (token.IsValid())
        {
            last_queue_submission = token;
            queue_submit_status = SyncSubmitStatus::Submitted;
        }
        else
        {
            last_queue_submission.Reset();
            queue_submit_status = SyncSubmitStatus::Failed;
        }
    }

    /// 未走到提交或提交失败：清空 token，避免与 Submitted 状态不一致。
    void ClearQueueSubmission(SyncSubmitStatus status)
    {
        last_queue_submission.Reset();
        queue_submit_status = status;
    }

public:

    /// 最近一次真实 queue submit 的凭据（可能无效 = 尚未成功提交）。
    const GpuSubmissionToken &GetLastQueueSubmission() const { return last_queue_submission; }

    /// 仅当最近一次队列提交成功且 token 有效时为 true（present 成败不参与）。
    bool HasValidQueueSubmission() const
    {
        return last_queue_submission.IsValid()
            && queue_submit_status == SyncSubmitStatus::Submitted;
    }

    virtual bool                WaitQueue           ()=0;
    virtual bool                WaitFence           ()=0;

    virtual RenderCmdBuffer *   BeginRender         ()=0;
    virtual void                EndRender           ()=0;

    /// 是否为窗口交换链目标。
    ///
    /// 决定渲染结束时的附件最终布局：交换链颜色附件转 PRESENT_SRC_KHR 交呈现引擎，
    /// 离屏附件转可采样布局。
    ///
    /// @note 与 `RenderAttachmentInfo::IsSwapchain()` 命名一致。
    /// @note 本函数刻意声明在接口最末：新增虚函数若插在中间，会整体平移后续槽位，
    ///       任何未随头文件重编译的旧目标文件都会因 vtable 错位而调用到错误的函数
    ///       （表现为随机段错误）。放在末尾可让既有槽位偏移保持不变。
    virtual bool                IsSwapchain        ()const{return false;}

public: // 车道（A1 双向跨帧排序；新虚函数一律追加在末尾，避免平移既有槽位）

    /// 本 RT 的车道：离屏 RT 用它表达「本 RT 的提交完成」
    virtual Semaphore *         GetLane             (){return nullptr;}
    virtual uint64_t            GetLaneValue        ()const{return 0;}

    /// 主帧车道：交换链 RT 用它表达「主帧提交完成」（离屏 prepass await 它上一次的值）
    virtual Semaphore *         GetMainLane         (){return nullptr;}
    virtual uint64_t            GetMainLaneValue    ()const{return 0;}

public:
    virtual ViewportInfo *      GetViewportInfo     ();
    virtual const ViewportInfo *GetViewportInfo     () const;

public: // 附件访问窗口（新虚函数一律追加在末尾，避免平移既有槽位）

    /// 颜色附件当前是否可被外部访问（读回 / 布局转换 / 拷贝都算访问）。
    ///
    /// 交换链 RT：只有在本帧 acquire 之后、Present 之前为真——窗口外访问交换链颜色图会触发
    /// `vkQueueSubmit(): pSubmits[0] performs a layout transition on presentable VkImage ...,
    /// but the image has not been acquired`（真 VUID）。帧内唯一入口是
    /// `SwapchainRenderTarget::SetInFrameReadbackHook()`。
    ///
    /// 离屏 RT：恒为真（其 GPU 工作已由提交信号量/围栏排序，帧外读回是合法的）。
    virtual bool                IsColorReadbackWindowOpen()const{return true;}

    virtual void                MarkManagedCapturePass(bool,float) {}
    virtual bool                IsRenderRecordingValid() const { return true; }

    /// 交换链当前 acquired image 下标（仅 WSI 用；离屏目标恒为 0）。不是全局数据槽。
    virtual uint32_t            GetSwapchainImageIndex() const { return 0u; }
};//class IRenderTarget

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
